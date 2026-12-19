#include "shared.h"
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl.h>
#include <wrl/module.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <string>

using namespace usb_camera;
using namespace Microsoft::WRL;
using namespace std::chrono_literals;

namespace {
HMODULE dllModule;
constexpr DWORD streamId = 0;
constexpr auto framePeriod = std::chrono::nanoseconds(1'000'000'000 / fps);

enum class FrameRead { received, delayed, unavailable };

FrameRead readFrame(std::span<uint8_t> pixels, VideoFormat format) {
    const auto open = [] {
        return CreateFileW(videoPipe, GENERIC_READ | FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    };
    const ULONGLONG deadline = GetTickCount64() + 40;
    HANDLE pipe = open();
    if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(videoPipe, 8)) {
        pipe = open();
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_PIPE_BUSY || error == ERROR_SEM_TIMEOUT ? FrameRead::delayed : FrameRead::unavailable;
    }
    OVERLAPPED operation{};
    operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool ok = operation.hEvent != nullptr;
    if (ok) {
        const uint8_t request = format == fullHd ? requestFullHd : requestHd;
        DWORD bytes = 0;
        if (!WriteFile(pipe, &request, 1, &bytes, &operation)) {
            if (GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(operation.hEvent, 5) != WAIT_OBJECT_0) CancelIoEx(pipe, &operation);
                ok = GetOverlappedResult(pipe, &operation, &bytes, TRUE) != FALSE;
            } else {
                ok = false;
            }
        }
        ok = ok && bytes == 1;
    }
    size_t position = 0;
    while (ok && position < pixels.size()) {
        DWORD bytes = 0;
        ResetEvent(operation.hEvent);
        if (!ReadFile(pipe, pixels.data() + position, static_cast<DWORD>(pixels.size() - position), &bytes, &operation)) {
            const DWORD error = GetLastError();
            const ULONGLONG now = GetTickCount64();
            if (error != ERROR_IO_PENDING) {
                ok = false;
            } else {
                const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
                if (WaitForSingleObject(operation.hEvent, remaining) != WAIT_OBJECT_0) CancelIoEx(pipe, &operation);
                ok = GetOverlappedResult(pipe, &operation, &bytes, TRUE) != FALSE;
            }
        }
        if (!bytes) ok = false;
        position += bytes;
    }
    if (ok && position == pixels.size()) {
        const uint8_t ack = 1;
        DWORD bytes = 0;
        ResetEvent(operation.hEvent);
        if (!WriteFile(pipe, &ack, 1, &bytes, &operation) && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(operation.hEvent, 5) != WAIT_OBJECT_0) CancelIoEx(pipe, &operation);
            GetOverlappedResult(pipe, &operation, &bytes, TRUE);
        }
    }
    if (operation.hEvent) CloseHandle(operation.hEvent);
    CloseHandle(pipe);
    return ok && position == pixels.size() ? FrameRead::received : FrameRead::delayed;
}

#define RETURN_IF_FAILED(expression) do { const HRESULT checkedResult = (expression); if (FAILED(checkedResult)) return checkedResult; } while (false)

HRESULT setStreamAttributes(IMFAttributes* attributes) {
    RETURN_IF_FAILED(attributes->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE));
    RETURN_IF_FAILED(attributes->SetUINT32(MF_DEVICESTREAM_STREAM_ID, streamId));
    RETURN_IF_FAILED(attributes->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, TRUE));
    return attributes->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
}

HRESULT createVideoType(VideoFormat format, IMFMediaType** type) {
    ComPtr<IMFMediaType> mediaType;
    RETURN_IF_FAILED(MFCreateMediaType(&mediaType));
    RETURN_IF_FAILED(mediaType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    RETURN_IF_FAILED(mediaType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    RETURN_IF_FAILED(mediaType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    RETURN_IF_FAILED(mediaType->SetUINT32(MF_MT_DEFAULT_STRIDE, format.width));
    RETURN_IF_FAILED(mediaType->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    RETURN_IF_FAILED(mediaType->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    RETURN_IF_FAILED(mediaType->SetUINT32(MF_MT_SAMPLE_SIZE, format.bytes()));
    RETURN_IF_FAILED(MFSetAttributeSize(mediaType.Get(), MF_MT_FRAME_SIZE, format.width, format.height));
    RETURN_IF_FAILED(MFSetAttributeRatio(mediaType.Get(), MF_MT_FRAME_RATE, fps, 1));
    RETURN_IF_FAILED(MFSetAttributeRatio(mediaType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    return mediaType.CopyTo(type);
}

class VideoStream final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
    ChainInterfaces<IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator>, FtmBase> {
public:
    HRESULT RuntimeClassInitialize() {
        RETURN_IF_FAILED(MFCreateEventQueue(&events_));
        ComPtr<IMFMediaType> hdType, fullHdType;
        RETURN_IF_FAILED(createVideoType(hd, &hdType));
        RETURN_IF_FAILED(createVideoType(fullHd, &fullHdType));
        IMFMediaType* types[] = {hdType.Get(), fullHdType.Get()};
        RETURN_IF_FAILED(MFCreateStreamDescriptor(streamId, 2, types, &descriptor_));
        RETURN_IF_FAILED(setStreamAttributes(descriptor_.Get()));
        ComPtr<IMFMediaTypeHandler> handler;
        RETURN_IF_FAILED(descriptor_->GetMediaTypeHandler(&handler));
        return handler->SetCurrentMediaType(hdType.Get());
    }

    void SetSource(IMFMediaSource* source) {
        std::lock_guard guard(mutex_);
        source_ = source;
    }

    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override { return events_->GetEvent(flags, event); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override { return events_->BeginGetEvent(callback, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override { return events_->EndGetEvent(result, event); }
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID guid, HRESULT status, const PROPVARIANT* eventValue) override {
        return events_->QueueEventParamVar(type, guid, status, eventValue);
    }
    STDMETHODIMP GetMediaSource(IMFMediaSource** source) override {
        if (!source) return E_POINTER;
        *source = nullptr;
        std::lock_guard guard(mutex_);
        return shutdown_ || !source_ ? MF_E_SHUTDOWN : source_.CopyTo(source);
    }
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** descriptor) override {
        std::lock_guard guard(mutex_);
        return shutdown_ ? MF_E_SHUTDOWN : descriptor_.CopyTo(descriptor);
    }
    STDMETHODIMP RequestSample(IUnknown* token) override {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALIDREQUEST;
        if (requests_.size() >= 16) return MF_E_NOTACCEPTING;
        try {
            requests_.emplace_back(token);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        wake_.notify_one();
        return S_OK;
    }

    STDMETHODIMP SetStreamState(MF_STREAM_STATE state) override {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return setState(state);
    }
    STDMETHODIMP GetStreamState(MF_STREAM_STATE* state) override {
        if (!state) return E_POINTER;
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *state = state_;
        return S_OK;
    }

    HRESULT Start(IMFMediaType* type, VideoFormat format, const PROPVARIANT* startedAt) {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        ComPtr<IMFMediaTypeHandler> handler;
        RETURN_IF_FAILED(descriptor_->GetMediaTypeHandler(&handler));
        RETURN_IF_FAILED(handler->SetCurrentMediaType(type));
        if (format_ != format) {
            format_ = format;
            requests_.clear();
            ++generation_;
            wake_.notify_all();
        }
        RETURN_IF_FAILED(setState(MF_STREAM_STATE_RUNNING));
        return QueueEvent(MEStreamStarted, GUID_NULL, S_OK, startedAt);
    }
    HRESULT Stop() {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        RETURN_IF_FAILED(setState(MF_STREAM_STATE_STOPPED));
        return QueueEvent(MEStreamStopped, GUID_NULL, S_OK, nullptr);
    }
    void Shutdown() {
        std::jthread worker;
        ComPtr<IMFMediaSource> source;
        {
            std::lock_guard guard(mutex_);
            if (shutdown_) return;
            shutdown_ = true;
            requests_.clear();
            worker = std::move(worker_);
            source = std::move(source_);
            wake_.notify_all();
        }
        if (worker.joinable()) worker.join();
        if (events_) events_->Shutdown();
    }

private:
    HRESULT setState(MF_STREAM_STATE state) {
        if (state != MF_STREAM_STATE_RUNNING && state != MF_STREAM_STATE_STOPPED &&
            state != MF_STREAM_STATE_PAUSED) return E_INVALIDARG;
        if (state_ == state) return S_OK;
        if (state == MF_STREAM_STATE_PAUSED && state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALID_STATE_TRANSITION;
        if (state == MF_STREAM_STATE_RUNNING && !worker_.joinable()) {
            try {
                worker_ = std::jthread([this] { deliverSamples(); });
            } catch (const std::system_error&) {
                return E_FAIL;
            }
        }
        state_ = state;
        ++generation_;
        if (state == MF_STREAM_STATE_STOPPED) requests_.clear();
        wake_.notify_all();
        return S_OK;
    }

    void deliverSamples() noexcept {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) {
            QueueEvent(MEError, GUID_NULL, initialized, nullptr);
            return;
        }
        try {
            std::vector<uint8_t> pixels;
            std::vector<uint8_t> lastFrame;
            pixels.reserve(fullHd.bytes());
            lastFrame.reserve(fullHd.bytes());
            auto lastReceived = std::chrono::steady_clock::time_point{};
            unsigned lastGeneration = 0;
            auto next = std::chrono::steady_clock::now();
            std::unique_lock lock(mutex_);
            for (;;) {
                wake_.wait(lock, [&] { return shutdown_ ||
                    (state_ == MF_STREAM_STATE_RUNNING && !requests_.empty()); });
                if (shutdown_) break;
                const auto generation = generation_;
                if (wake_.wait_until(lock, next, [&] { return shutdown_ || generation_ != generation; })) continue;
                auto token = std::move(requests_.front());
                requests_.pop_front();
                const auto format = format_;
                next = std::max(next + framePeriod, std::chrono::steady_clock::now() + framePeriod);
                lock.unlock();

                pixels.resize(format.bytes());
                if (lastGeneration != generation) lastFrame.clear();
                const auto read = readFrame(pixels, format);
                const auto now = std::chrono::steady_clock::now();
                std::span<const uint8_t> output = pixels;
                if (read == FrameRead::received) {
                    lastFrame.swap(pixels);
                    lastGeneration = generation;
                    lastReceived = now;
                    output = lastFrame;
                } else if (read == FrameRead::delayed && !lastFrame.empty() && now - lastReceived < 120ms) {
                    output = lastFrame;
                } else {
                    lastFrame.clear();
                    blackFrame(pixels, format);
                }
                ComPtr<IMFSample> sample;
                const HRESULT result = makeSample(output, format, token.Get(), &sample);
                lock.lock();
                if (shutdown_ || generation_ != generation) continue;
                if (SUCCEEDED(result)) {
                    events_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
                } else {
                    QueueEvent(MEError, GUID_NULL, result, nullptr);
                }
            }
        } catch (const std::bad_alloc&) {
            QueueEvent(MEError, GUID_NULL, E_OUTOFMEMORY, nullptr);
        }
        CoUninitialize();
    }

    static HRESULT makeSample(std::span<const uint8_t> pixels, VideoFormat format, IUnknown* token, IMFSample** sample) {
        ComPtr<IMFMediaBuffer> buffer;
        RETURN_IF_FAILED(MFCreate2DMediaBuffer(format.width, format.height, MFVideoFormat_NV12.Data1, FALSE, &buffer));
        ComPtr<IMF2DBuffer> planar;
        RETURN_IF_FAILED(buffer.As(&planar));
        RETURN_IF_FAILED(planar->ContiguousCopyFrom(pixels.data(), format.bytes()));
        RETURN_IF_FAILED(buffer->SetCurrentLength(format.bytes()));
        ComPtr<IMFSample> result;
        RETURN_IF_FAILED(MFCreateSample(&result));
        RETURN_IF_FAILED(result->AddBuffer(buffer.Get()));
        RETURN_IF_FAILED(result->SetSampleTime(MFGetSystemTime()));
        RETURN_IF_FAILED(result->SetSampleDuration(10'000'000 / fps));
        if (token) RETURN_IF_FAILED(result->SetUnknown(MFSampleExtension_Token, token));
        return result.CopyTo(sample);
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<ComPtr<IUnknown>> requests_;
    std::jthread worker_;
    ComPtr<IMFMediaEventQueue> events_;
    ComPtr<IMFStreamDescriptor> descriptor_;
    ComPtr<IMFMediaSource> source_;
    MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
    VideoFormat format_ = hd;
    unsigned generation_ = 0;
    bool shutdown_ = false;
};

class VideoSource final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
    ChainInterfaces<IMFMediaSourceEx, IMFMediaSource, IMFMediaEventGenerator>,
    IMFGetService, IKsControl, IMFSampleAllocatorControl, FtmBase> {
public:
    HRESULT RuntimeClassInitialize(IMFAttributes* activation) {
        RETURN_IF_FAILED(MFCreateEventQueue(&events_));
        RETURN_IF_FAILED(MFCreateAttributes(&attributes_, 6));
        RETURN_IF_FAILED(activation->CopyAllItems(attributes_.Get()));
        RETURN_IF_FAILED(attributes_->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
        ComPtr<IMFSensorProfileCollection> profiles;
        ComPtr<IMFSensorProfile> profile;
        RETURN_IF_FAILED(MFCreateSensorProfileCollection(&profiles));
        RETURN_IF_FAILED(MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, 0, nullptr, &profile));
        RETURN_IF_FAILED(profile->AddProfileFilter(streamId, L"((RES==;FRT<=30,1;SUT==))"));
        RETURN_IF_FAILED(profiles->AddProfile(profile.Get()));
        RETURN_IF_FAILED(attributes_->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, profiles.Get()));
        RETURN_IF_FAILED(MFCreateAttributes(&streamAttributes_, 4));
        RETURN_IF_FAILED(setStreamAttributes(streamAttributes_.Get()));
        RETURN_IF_FAILED(MakeAndInitialize<VideoStream>(&stream_));
        ComPtr<IMFStreamDescriptor> descriptor;
        RETURN_IF_FAILED(stream_->GetStreamDescriptor(&descriptor));
        IMFStreamDescriptor* descriptors[] = {descriptor.Get()};
        RETURN_IF_FAILED(MFCreatePresentationDescriptor(1, descriptors, &presentation_));
        RETURN_IF_FAILED(presentation_->SelectStream(0));
        stream_->SetSource(this);
        return S_OK;
    }

    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override { return events_->GetEvent(flags, event); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override { return events_->BeginGetEvent(callback, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override { return events_->EndGetEvent(result, event); }
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID guid, HRESULT status, const PROPVARIANT* eventValue) override {
        return events_->QueueEventParamVar(type, guid, status, eventValue);
    }
    STDMETHODIMP GetCharacteristics(DWORD* characteristics) override {
        if (!characteristics) return E_POINTER;
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *characteristics = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** descriptor) override {
        std::lock_guard guard(mutex_);
        return shutdown_ ? MF_E_SHUTDOWN : presentation_->Clone(descriptor);
    }
    STDMETHODIMP Start(IMFPresentationDescriptor* presentation, const GUID* timeFormat, const PROPVARIANT* position) override {
        if (!presentation || !position) return E_INVALIDARG;
        if (timeFormat && *timeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;

        DWORD count = 0;
        RETURN_IF_FAILED(presentation->GetStreamDescriptorCount(&count));
        if (count != 1) return MF_E_INVALIDREQUEST;
        BOOL selected = FALSE;
        ComPtr<IMFStreamDescriptor> descriptor;
        RETURN_IF_FAILED(presentation->GetStreamDescriptorByIndex(0, &selected, &descriptor));
        DWORD id = 0;
        RETURN_IF_FAILED(descriptor->GetStreamIdentifier(&id));
        if (!selected || id != streamId) return MF_E_INVALIDREQUEST;
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> type;
        RETURN_IF_FAILED(descriptor->GetMediaTypeHandler(&handler));
        RETURN_IF_FAILED(handler->GetCurrentMediaType(&type));
        GUID subtype{};
        RETURN_IF_FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype));
        if (subtype != MFVideoFormat_NV12) return MF_E_INVALIDMEDIATYPE;
        VideoFormat format{};
        UINT32 numerator = 0, denominator = 0;
        RETURN_IF_FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &format.width, &format.height));
        RETURN_IF_FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &numerator, &denominator));
        if ((format != hd && format != fullHd) || !denominator || numerator != uint64_t(fps) * denominator) {
            return MF_E_INVALIDMEDIATYPE;
        }

        PROPVARIANT startedAt{};
        startedAt.vt = VT_I8;
        startedAt.hVal.QuadPart = MFGetSystemTime();
        RETURN_IF_FAILED(events_->QueueEventParamUnk(announced_ ? MEUpdatedStream : MENewStream,
            GUID_NULL, S_OK, static_cast<IMFMediaStream2*>(stream_.Get())));
        announced_ = true;
        RETURN_IF_FAILED(stream_->Start(type.Get(), format, &startedAt));
        running_ = true;
        return QueueEvent(MESourceStarted, GUID_NULL, S_OK, &startedAt);
    }
    STDMETHODIMP Stop() override {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (!running_) return MF_E_INVALID_STATE_TRANSITION;
        RETURN_IF_FAILED(stream_->Stop());
        running_ = false;
        return QueueEvent(MESourceStopped, GUID_NULL, S_OK, nullptr);
    }
    STDMETHODIMP Pause() override {
        std::lock_guard guard(mutex_);
        return shutdown_ ? MF_E_SHUTDOWN : MF_E_INVALID_STATE_TRANSITION;
    }
    STDMETHODIMP Shutdown() override {
        ComPtr<VideoStream> stream;
        {
            std::lock_guard guard(mutex_);
            if (shutdown_) return S_OK;
            shutdown_ = true;
            stream = std::move(stream_);
        }
        if (stream) stream->Shutdown();
        return events_->Shutdown();
    }

    STDMETHODIMP GetSourceAttributes(IMFAttributes** attributes) override {
        std::lock_guard guard(mutex_);
        return shutdown_ ? MF_E_SHUTDOWN : attributes_.CopyTo(attributes);
    }
    STDMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** attributes) override {
        std::lock_guard guard(mutex_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return id == streamId ? streamAttributes_.CopyTo(attributes) : MF_E_INVALIDSTREAMNUMBER;
    }
    STDMETHODIMP SetD3DManager(IUnknown*) override {
        std::lock_guard guard(mutex_);
        return shutdown_ ? MF_E_SHUTDOWN : S_OK;
    }
    STDMETHODIMP GetService(REFGUID, REFIID, void** object) override {
        if (object) *object = nullptr;
        return MF_E_UNSUPPORTED_SERVICE;
    }
    STDMETHODIMP KsProperty(PKSPROPERTY, ULONG, void*, ULONG, ULONG* returned) override { return unsupportedKs(returned); }
    STDMETHODIMP KsMethod(PKSMETHOD, ULONG, void*, ULONG, ULONG* returned) override { return unsupportedKs(returned); }
    STDMETHODIMP KsEvent(PKSEVENT, ULONG, void*, ULONG, ULONG* returned) override { return unsupportedKs(returned); }
    STDMETHODIMP SetDefaultAllocator(DWORD id, IUnknown*) override { return id == streamId ? S_OK : MF_E_INVALIDSTREAMNUMBER; }
    STDMETHODIMP GetAllocatorUsage(DWORD id, DWORD* input, MFSampleAllocatorUsage* usage) override {
        if (id != streamId) return MF_E_INVALIDSTREAMNUMBER;
        if (!input || !usage) return E_POINTER;
        *input = streamId;
        *usage = MFSampleAllocatorUsage_UsesCustomAllocator;
        return S_OK;
    }

private:
    static HRESULT unsupportedKs(ULONG* returned) {
        if (returned) *returned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    std::mutex mutex_;
    ComPtr<IMFMediaEventQueue> events_;
    ComPtr<IMFAttributes> attributes_;
    ComPtr<IMFAttributes> streamAttributes_;
    ComPtr<IMFPresentationDescriptor> presentation_;
    ComPtr<VideoStream> stream_;
    bool running_ = false;
    bool announced_ = false;
    bool shutdown_ = false;
};

class CameraActivate final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
    ChainInterfaces<IMFActivate, IMFAttributes>, FtmBase> {
public:
    HRESULT RuntimeClassInitialize() { return MFCreateAttributes(&attributes_, 4); }

    STDMETHODIMP ActivateObject(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        std::lock_guard guard(mutex_);
        if (!source_) RETURN_IF_FAILED(MakeAndInitialize<VideoSource>(&source_, attributes_.Get()));
        return source_.CopyTo(iid, object);
    }
    STDMETHODIMP ShutdownObject() override {
        std::lock_guard guard(mutex_);
        if (source_) source_->Shutdown();
        source_.Reset();
        return S_OK;
    }
    STDMETHODIMP DetachObject() override {
        std::lock_guard guard(mutex_);
        source_.Reset();
        return S_OK;
    }

    STDMETHODIMP GetItem(REFGUID key, PROPVARIANT* attributeValue) override { return attributes_->GetItem(key, attributeValue); }
    STDMETHODIMP GetItemType(REFGUID key, MF_ATTRIBUTE_TYPE* type) override { return attributes_->GetItemType(key, type); }
    STDMETHODIMP CompareItem(REFGUID key, REFPROPVARIANT attributeValue, BOOL* result) override { return attributes_->CompareItem(key, attributeValue, result); }
    STDMETHODIMP Compare(IMFAttributes* other, MF_ATTRIBUTES_MATCH_TYPE type, BOOL* result) override { return attributes_->Compare(other, type, result); }
    STDMETHODIMP GetUINT32(REFGUID key, UINT32* attributeValue) override { return attributes_->GetUINT32(key, attributeValue); }
    STDMETHODIMP GetUINT64(REFGUID key, UINT64* attributeValue) override { return attributes_->GetUINT64(key, attributeValue); }
    STDMETHODIMP GetDouble(REFGUID key, double* attributeValue) override { return attributes_->GetDouble(key, attributeValue); }
    STDMETHODIMP GetGUID(REFGUID key, GUID* attributeValue) override { return attributes_->GetGUID(key, attributeValue); }
    STDMETHODIMP GetStringLength(REFGUID key, UINT32* length) override { return attributes_->GetStringLength(key, length); }
    STDMETHODIMP GetString(REFGUID key, LPWSTR attributeValue, UINT32 size, UINT32* length) override { return attributes_->GetString(key, attributeValue, size, length); }
    STDMETHODIMP GetAllocatedString(REFGUID key, LPWSTR* attributeValue, UINT32* length) override { return attributes_->GetAllocatedString(key, attributeValue, length); }
    STDMETHODIMP GetBlobSize(REFGUID key, UINT32* size) override { return attributes_->GetBlobSize(key, size); }
    STDMETHODIMP GetBlob(REFGUID key, UINT8* attributeValue, UINT32 size, UINT32* length) override { return attributes_->GetBlob(key, attributeValue, size, length); }
    STDMETHODIMP GetAllocatedBlob(REFGUID key, UINT8** attributeValue, UINT32* size) override { return attributes_->GetAllocatedBlob(key, attributeValue, size); }
    STDMETHODIMP GetUnknown(REFGUID key, REFIID iid, LPVOID* object) override { return attributes_->GetUnknown(key, iid, object); }
    STDMETHODIMP SetItem(REFGUID key, REFPROPVARIANT attributeValue) override { return attributes_->SetItem(key, attributeValue); }
    STDMETHODIMP DeleteItem(REFGUID key) override { return attributes_->DeleteItem(key); }
    STDMETHODIMP DeleteAllItems() override { return attributes_->DeleteAllItems(); }
    STDMETHODIMP SetUINT32(REFGUID key, UINT32 attributeValue) override { return attributes_->SetUINT32(key, attributeValue); }
    STDMETHODIMP SetUINT64(REFGUID key, UINT64 attributeValue) override { return attributes_->SetUINT64(key, attributeValue); }
    STDMETHODIMP SetDouble(REFGUID key, double attributeValue) override { return attributes_->SetDouble(key, attributeValue); }
    STDMETHODIMP SetGUID(REFGUID key, REFGUID attributeValue) override { return attributes_->SetGUID(key, attributeValue); }
    STDMETHODIMP SetString(REFGUID key, LPCWSTR attributeValue) override { return attributes_->SetString(key, attributeValue); }
    STDMETHODIMP SetBlob(REFGUID key, const UINT8* attributeValue, UINT32 size) override { return attributes_->SetBlob(key, attributeValue, size); }
    STDMETHODIMP SetUnknown(REFGUID key, IUnknown* attributeValue) override { return attributes_->SetUnknown(key, attributeValue); }
    STDMETHODIMP LockStore() override { return attributes_->LockStore(); }
    STDMETHODIMP UnlockStore() override { return attributes_->UnlockStore(); }
    STDMETHODIMP GetCount(UINT32* count) override { return attributes_->GetCount(count); }
    STDMETHODIMP GetItemByIndex(UINT32 index, GUID* key, PROPVARIANT* attributeValue) override { return attributes_->GetItemByIndex(index, key, attributeValue); }
    STDMETHODIMP CopyAllItems(IMFAttributes* destination) override { return attributes_->CopyAllItems(destination); }

private:
    std::mutex mutex_;
    ComPtr<IMFAttributes> attributes_;
    ComPtr<VideoSource> source_;
};

class CameraFactory final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory, FtmBase> {
public:
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        ComPtr<CameraActivate> activation;
        RETURN_IF_FAILED(MakeAndInitialize<CameraActivate>(&activation));
        return activation.CopyTo(iid, object);
    }

    STDMETHODIMP LockServer(BOOL lock) override {
        auto& module = Module<InProc>::GetModule();
        if (lock) module.IncrementObjectCount();
        else module.DecrementObjectCount();
        return S_OK;
    }
};

constexpr wchar_t registryClass[] = LR"(SOFTWARE\Classes\CLSID\{531A4D80-4BCE-45B9-A0DF-4213A67B4825})";
} // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) dllModule = module;
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** object) {
    if (!object) return E_POINTER;
    *object = nullptr;
    if (clsid != cameraClsid) return CLASS_E_CLASSNOTAVAILABLE;
    Module<InProc>::GetModule();
    const auto factory = Make<CameraFactory>();
    return factory ? factory.CopyTo(iid, object) : E_OUTOFMEMORY;
}

STDAPI DllCanUnloadNow() {
    return Module<InProc>::GetModule().GetObjectCount() == 0 ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(dllModule, path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) return HRESULT_FROM_WIN32(GetLastError());

    HKEY key = nullptr;
    const std::wstring subkey = std::wstring(registryClass) + LR"(\InprocServer32)";
    LONG code = RegCreateKeyExW(HKEY_LOCAL_MACHINE, subkey.c_str(), 0, nullptr, 0,
        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
    if (code != ERROR_SUCCESS) return HRESULT_FROM_WIN32(code);
    code = RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(path), (length + 1) * sizeof(wchar_t));
    constexpr wchar_t model[] = L"Both";
    if (code == ERROR_SUCCESS) {
        code = RegSetValueExW(key, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(model), sizeof(model));
    }
    RegCloseKey(key);
    return HRESULT_FROM_WIN32(code);
}

STDAPI DllUnregisterServer() {
    const LONG code = RegDeleteTreeW(HKEY_LOCAL_MACHINE, registryClass);
    return code == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(code);
}
