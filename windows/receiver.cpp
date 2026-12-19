#include <winsock2.h>
#include <ws2tcpip.h>
#include "shared.h"
#include "receiver.h"

#include <audioclient.h>
#include <avrt.h>
#include <bcrypt.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <propkeydef.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <sddl.h>
#include <setupapi.h>
#include <wmcodecdsp.h>
#include <wincred.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

namespace usb_camera {
namespace {

using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::microseconds;
enum class Rotation { none, clockwise, halfTurn, counterclockwise };
struct VideoFrame {
    VideoFormat format;
    std::vector<uint8_t> pixels;
    Rotation rotation = Rotation::none;
};
using Frame = std::shared_ptr<const VideoFrame>;

struct Error {
    std::wstring message;
};

void check(HRESULT result, const wchar_t* description) {
    if (SUCCEEDED(result)) return;
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(result));
    throw Error{std::wstring(description) + L" (" + code + L")"};
}

} // namespace
} // namespace usb_camera
#include "local_tls.h"
namespace usb_camera {
namespace {

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) : value_(value) {}
    ~Handle() { if (valid()) CloseHandle(value_); }
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return value_; }
private:
    HANDLE value_;
};

class ComThread {
public:
    ComThread() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), L"COMを初期化できません"); }
    ~ComThread() { CoUninitialize(); }
};

class Socket {
public:
    Socket() : value_(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        if (value_ == INVALID_SOCKET) throw Error{L"USB転送用ソケットを作成できません。"};
    }
    ~Socket() { closesocket(value_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    const PairingKey& certificate() const { return tls_->fingerprint; }

    void connect(unsigned port, const Device& device = {}) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<u_short>(port));
        address.sin_addr.s_addr = device.peer ? device.peer : htonl(INADDR_LOOPBACK);
        if (device.peer) {
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = device.local;
            const DWORD adapter = htonl(device.adapter);
            if (setsockopt(value_, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<const char*>(&adapter), sizeof(adapter)) ||
                bind(value_, reinterpret_cast<sockaddr*>(&local), sizeof(local)))
                throw Error{L"ネットワークが変わりました。一覧を更新してください。"};
        }
        u_long nonblocking = 1;
        ioctlsocket(value_, FIONBIO, &nonblocking);
        if (::connect(value_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
            WSAPOLLFD event{value_, POLLWRNORM, 0};
            if (WSAGetLastError() != WSAEWOULDBLOCK || WSAPoll(&event, 1, 2800) <= 0 ||
                (event.revents & (POLLERR | POLLHUP | POLLNVAL)) || !(event.revents & POLLWRNORM))
                throw Error{L"Androidで選んだ接続方法と配信の待機状態を確認してください。"};
        }
        nonblocking = 0;
        ioctlsocket(value_, FIONBIO, &nonblocking);
        const BOOL noDelay = TRUE;
        setsockopt(value_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
        receiveTimeout(3500);
        const DWORD timeout = device.peer ? 1000 : 250;
        setsockopt(value_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        if (device.peer) {
            tls_ = std::make_unique<LocalTls>(value_);
            tls_->handshake();
        }
    }

    void receiveTimeout(DWORD milliseconds) {
        setsockopt(value_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof(milliseconds));
    }

    bool receive(std::span<uint8_t> data) {
        if (tls_) return tls_->receive(data);
        while (!data.empty()) {
            const int count = recv(value_, reinterpret_cast<char*>(data.data()), static_cast<int>(data.size()), 0);
            if (count <= 0) return false;
            data = data.subspan(count);
        }
        return true;
    }

    bool send(std::span<const uint8_t> data) {
        if (tls_) return tls_->send(data);
        while (!data.empty()) {
            const int count = ::send(value_, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0);
            if (count <= 0) return false;
            data = data.subspan(count);
        }
        return true;
    }

    void cancel() { ::shutdown(value_, SD_BOTH); }

private:
    SOCKET value_;
    std::unique_ptr<LocalTls> tls_;
};

std::wstring environment(const wchar_t* key) {
    const DWORD length = GetEnvironmentVariableW(key, nullptr, 0);
    if (!length) return {};
    std::wstring value(length, L'\0');
    const DWORD actual = GetEnvironmentVariableW(key, value.data(), length);
    if (!actual || actual >= length) return {};
    value.resize(actual);
    return value;
}

std::wstring findAdb() {
    std::vector<std::filesystem::path> candidates;
    for (const wchar_t* key : {L"ANDROID_HOME", L"ANDROID_SDK_ROOT"}) {
        const auto value = environment(key);
        if (!value.empty()) candidates.emplace_back(std::filesystem::path(value) / L"platform-tools" / L"adb.exe");
    }
    for (const auto& [key, path] : {std::pair{L"LOCALAPPDATA", L"Android\\Sdk"},
                                   std::pair{L"ProgramFiles(x86)", L"Android\\android-sdk"}}) {
        const auto value = environment(key);
        if (!value.empty()) candidates.emplace_back(std::filesystem::path(value) / path / L"platform-tools" / L"adb.exe");
    }
    // Search PATH explicitly. SearchPath's default order includes the working directory.
    std::wstring directories = environment(L"PATH");
    for (size_t start = 0; start < directories.size();) {
        const size_t end = directories.find(L';', start);
        auto value = directories.substr(start, end == std::wstring::npos ? end : end - start);
        if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') value = value.substr(1, value.size() - 2);
        if (!value.empty()) candidates.emplace_back(std::filesystem::path(value) / L"adb.exe");
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    for (const auto& candidate : candidates) {
        std::error_code error;
        if (candidate.is_absolute() && std::filesystem::is_regular_file(candidate, error)) return candidate.wstring();
    }
    throw Error{L"adb.exeが見つかりません。Android SDK Platform-Toolsを用意し、ANDROID_HOMEまたはPATHを設定してください。"};
}

struct CommandResult {
    DWORD exitCode;
    std::string output;
};

CommandResult runAdb(const std::wstring& path, const std::wstring& parameters, DWORD timeout) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inherit, 8192)) throw Error{L"ADBの出力を取得できません。"};
    const Handle input(readEnd);
    const Handle output(writeEnd);
    if (!SetHandleInformation(input.get(), HANDLE_FLAG_INHERIT, 0)) throw Error{L"ADBの出力を取得できません。"};
    const Handle nul(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));
    if (!nul.valid()) throw Error{L"ADBを起動できません。"};
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul.get();
    startup.hStdOutput = output.get();
    startup.hStdError = output.get();

    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + path + L"\" " + parameters;
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) {
        throw Error{L"adb.exeを起動できません。"};
    }
    const Handle processHandle(process.hProcess);
    const Handle threadHandle(process.hThread);
    if (WaitForSingleObject(processHandle.get(), timeout) != WAIT_OBJECT_0) {
        TerminateProcess(processHandle.get(), ERROR_TIMEOUT);
        WaitForSingleObject(processHandle.get(), 250);
        throw Error{L"ADBの応答がタイムアウトしました。"};
    }

    DWORD code = ERROR_GEN_FAILURE;
    GetExitCodeProcess(processHandle.get(), &code);
    std::array<char, 8192> buffer{};
    DWORD available = 0;
    DWORD count = 0;
    if (PeekNamedPipe(input.get(), nullptr, 0, nullptr, &available, nullptr) && available) {
        ReadFile(input.get(), buffer.data(), std::min<DWORD>(available, static_cast<DWORD>(buffer.size())),
                 &count, nullptr);
    }
    return {code, std::string(buffer.data(), count)};
}

std::string lastLine(std::string_view output) {
    const auto end = output.find_last_not_of(" \t\r\n");
    if (end == std::string_view::npos) return {};
    const auto line = output.find_last_of("\r\n", end);
    const auto start = line == std::string_view::npos ? 0 : line + 1;
    return std::string(output.substr(start, end - start + 1));
}

constexpr std::wstring_view credentialPrefix = L"AndroidUsbCamera/";

std::wstring credentialName(const std::wstring& serial) {
    return std::wstring(credentialPrefix) + serial;
}

bool validSerial(std::wstring_view serial) {
    return !serial.empty() && serial.size() <= 128 &&
        serial.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.:") == std::wstring_view::npos;
}

bool validTransport(std::wstring_view value) {
    return !value.empty() && value.size() <= 20 && value.find_first_not_of(L"0123456789") == std::wstring_view::npos;
}

std::wstring fromUtf8(std::string_view value) {
    if (value.empty()) return {};
    const int size = static_cast<int>(value.size());
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, result.data(), length);
    return result;
}

std::vector<std::wstring> physicalUsbIds() {
    const HDEVINFO interfaces = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (interfaces == INVALID_HANDLE_VALUE) return {};
    struct Guard {
        HDEVINFO set;
        ~Guard() { SetupDiDestroyDeviceInfoList(set); }
    } guard{interfaces};
    std::vector<std::wstring> ids;
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(interfaces, i, &info); ++i) {
        wchar_t id[512]{};
        if (!SetupDiGetDeviceInstanceIdW(interfaces, &info, id, ARRAYSIZE(id), nullptr)) continue;
        const std::wstring_view full(id);
        const auto delimiter = full.find_last_of(L'\\');
        if (delimiter != std::wstring_view::npos) ids.emplace_back(full.substr(delimiter + 1));
    }
    return ids;
}

std::vector<Device> pairedDevices() {
    std::vector<Device> devices;
    const std::wstring filter = std::wstring(credentialPrefix) + L"*";
    DWORD count = 0;
    PCREDENTIALW* raw = nullptr;
    if (!CredEnumerateW(filter.c_str(), 0, &count, &raw)) return devices;
    const std::unique_ptr<PCREDENTIALW, decltype(&CredFree)> entries(raw, CredFree);
    for (DWORD i = 0; i < count; ++i) {
        const CREDENTIALW& entry = *raw[i];
        if (entry.Type != CRED_TYPE_GENERIC || !entry.TargetName || entry.CredentialBlobSize != 32) continue;
        const std::wstring_view target(entry.TargetName);
        if (!target.starts_with(credentialPrefix)) continue;
        std::wstring serial(target.substr(credentialPrefix.size()));
        if (!validSerial(serial)) continue;
        devices.push_back({std::move(serial), entry.UserName ? entry.UserName : L"", L"", UsbState::disconnected, true});
    }
    return devices;
}

DeviceList discoverDevices(const std::vector<Device>& previous = {}) {
    DeviceList result;
    result.entries = pairedDevices();
    try {
        const auto adb = findAdb();
        const auto command = runAdb(adb, L"devices -l", 3000);
        if (command.exitCode) throw Error{L"ADBでUSB端末を確認できません。"};
        const auto usbIds = physicalUsbIds();
        std::istringstream lines(command.output);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream info(line);
            std::string serialText, state;
            if (!(info >> serialText >> state) || (state != "device" && state != "unauthorized" && state != "offline")) continue;
            auto serial = fromUtf8(serialText);
            if (!validSerial(serial)) continue;
            std::wstring transport, model;
            bool usb = false;
            for (std::string field; info >> field;) {
                if (field.starts_with("transport_id:")) transport = fromUtf8(field.substr(13));
                if (field.starts_with("model:")) model = fromUtf8(field.substr(6));
                if (field.starts_with("usb:")) usb = true;
            }
            // ADB's libusb backend can omit "usb:" on Windows.
            if (!usb && std::none_of(usbIds.begin(), usbIds.end(), [&](const auto& id) {
                return _wcsicmp(id.c_str(), serial.c_str()) == 0;
            })) continue;
            std::replace(model.begin(), model.end(), L'_', L' ');
            auto existing = std::find_if(result.entries.begin(), result.entries.end(), [&](const Device& device) {
                return device.serial == serial;
            });
            if (existing == result.entries.end()) {
                result.entries.push_back(Device{std::move(serial), std::move(model), L"", UsbState::disconnected, false});
                existing = std::prev(result.entries.end());
            } else if (existing->name.empty()) {
                existing->name = std::move(model);
            }
            if (state == "device" && validTransport(transport)) {
                existing->usb = UsbState::connected;
                existing->transport = std::move(transport);
            } else {
                existing->usb = UsbState::unauthorized;
            }
        }
    } catch (const Error& failure) {
        result.notice = failure.message;
    }
    for (auto& device : result.entries) {
        if (!device.name.empty()) continue;
        const auto old = std::find_if(previous.begin(), previous.end(), [&](const Device& entry) {
            return entry.serial == device.serial && !entry.name.empty();
        });
        if (old != previous.end()) device.name = old->name;
        else device.name = L"Android (" + device.serial.substr(device.serial.size() > 4 ? device.serial.size() - 4 : 0) + L")";
    }
    std::sort(result.entries.begin(), result.entries.end(), [](const Device& a, const Device& b) {
        if (a.paired != b.paired) return a.paired;
        return std::tie(a.name, a.serial) < std::tie(b.name, b.serial);
    });
    return result;
}

class Forwarding {
public:
    explicit Forwarding(const Device& selected) : adb_(findAdb()) {
        if (selected.usb != UsbState::connected || !validTransport(selected.transport)) {
            throw Error{L"選んだ端末をUSBにつなぎ、このPCを許可してください。"};
        }
        device_ = L"-t " + selected.transport + L" ";
        const auto result = runAdb(adb_, device_ + L"get-serialno", 3000);
        if (result.exitCode || fromUtf8(lastLine(result.output)) != selected.serial) {
            throw Error{L"選んだ端末のUSB接続が変わりました。一覧を更新してから接続し直してください。"};
        }
    }

    ~Forwarding() {
        for (const unsigned port : ports_) {
            try { runAdb(adb_, device_ + L"forward --remove tcp:" + std::to_wstring(port), 750); }
            catch (...) {}
        }
    }

    unsigned add(unsigned remotePort) {
        const auto result = runAdb(adb_, device_ + L"forward tcp:0 tcp:" + std::to_wstring(remotePort), 3000);
        const auto port = lastLine(result.output);
        if (result.exitCode || port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) {
            throw Error{L"ADBのUSB転送を設定できません。"};
        }
        const unsigned local = static_cast<unsigned>(std::stoul(port));
        if (local == 0 || local > 65535) throw Error{L"ADBが無効な転送ポートを返しました。"};
        ports_.push_back(local);
        return local;
    }

private:
    std::wstring adb_;
    std::wstring device_;
    std::vector<unsigned> ports_;
};

struct Packet {
    DWORD type = 0;
    DWORD sequence = 0;
    int64_t captureUs = 0;
    std::vector<uint8_t> bytes;
};

uint32_t big32(std::span<const uint8_t> bytes) {
    return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) | bytes[3];
}

void receivePacket(Socket& socket, bool audio, DWORD sequence, Packet& packet, unsigned audioBytes = 0) {
    std::array<uint8_t, 24> header{};
    if (!socket.receive(header)) throw Error{L"接続が切れました。端末で「開始」を押して接続し直してください。"};
    const std::span<const uint8_t> fields(header);
    const DWORD type = big32(fields.subspan(4));
    const DWORD length = big32(fields.subspan(8));
    const DWORD actualSequence = big32(fields.subspan(12));
    const uint64_t time = (uint64_t(big32(fields.subspan(16))) << 32) | big32(fields.subspan(20));
    const bool video = (type == videoPacket || type == rotatedVideoPacket || type == video90Packet ||
        type == video270Packet) && length > 0 && length <= maxVideoPacket;
    const bool camera = (type == cameraStartedPacket || type == cameraRejectedPacket) && length == 1;
    const bool error = type == captureErrorPacket && length > 0 && length <= 640;
    const bool valid = audio ? type == audioPacket && length == audioBytes : video || camera || error;
    if (big32(fields) != packetMagic || sequence != actualSequence || time > INT64_MAX / 10u || time == 0 || !valid) {
        throw Error{L"Androidアプリから無効なデータを受信しました。"};
    }
    packet.type = type;
    packet.sequence = actualSequence;
    packet.captureUs = static_cast<int64_t>(time);
    packet.bytes.resize(length);
    if (!socket.receive(packet.bytes)) throw Error{L"接続が切れました。"};
}

struct AudioBlock {
    int64_t captureUs;
    std::array<float, audioSamples * 2> samples;
};

constexpr unsigned audioBlockMs = 20;

class Playout {
public:
    void clockTick(int64_t captureUs, unsigned delay) {
        std::lock_guard guard(mutex_);
        if (live_) audioAnchor_ = std::pair{Clock::now(), captureUs - int64_t(delay) * 1000};
    }

    void pushAudio(const Packet& packet) {
        AudioBlock block{};
        block.captureUs = packet.captureUs;
        std::lock_guard guard(mutex_);
        if (!live_) return;
        float peak = 0;
        const float gain = static_cast<float>(gain_) / 100;
        for (size_t i = 0; i < blockFrames_ * channels_; ++i) {
            float value = 0;
            if (floatAudio_) {
                std::memcpy(&value, packet.bytes.data() + i * sizeof(value), sizeof(value));
                if (!std::isfinite(value)) value = 0;
            } else {
                int16_t sample = 0;
                std::memcpy(&sample, packet.bytes.data() + i * sizeof(sample), sizeof(sample));
                value = static_cast<float>(sample) / 32768;
            }
            block.samples[i] = std::clamp(value * gain, -1.0f, 1.0f);
            peak = std::max(peak, std::abs(block.samples[i]));
        }
        if (audio_.size() >= maxAudioBlocks_) {
            audio_.pop_front();
            offset_ = 0;
        }
        audio_.push_back(block);
        level_ = static_cast<unsigned>(peak * 100);
    }

    void pushVideo(int64_t captureUs, Frame pixels) {
        std::lock_guard guard(mutex_);
        if (!live_) return;
        if (video_.size() >= maxVideoFrames_) video_.pop_front();
        video_.emplace_back(captureUs, std::move(pixels));
        const auto now = Clock::now();
        fpsTicks_.push_back(now);
        while (!fpsTicks_.empty() && now - fpsTicks_.front() >= 1s) fpsTicks_.pop_front();
    }

    void render(std::span<float> output, Clock::time_point playAt) {
        std::lock_guard guard(mutex_);
        if (!live_ || (buffering_ && audio_.size() < prebufferBlocks_) || audio_.empty()) {
            std::ranges::fill(output, 0.0f);
            buffering_ = true;
            audioAnchor_.reset();
            return;
        }

        buffering_ = false;
        const auto& first = audio_.front();
        audioAnchor_ = std::pair{playAt, first.captureUs + static_cast<int64_t>(offset_ * 1'000'000 / inputRate_)};
        // Small clock differences between Android capture and the Windows endpoint change the fill level.
        const double conversion = double(inputRate_) / sampleRate;
        const double queued = (static_cast<double>(audio_.size() * blockFrames_) - offset_) / conversion;
        rate_ = rate_ * 0.98 + std::clamp((queued - targetAudioFrames_) / 200000.0, -0.0025, 0.0025) * 0.02;

        for (size_t out = 0; out < output.size(); out += channels_) {
            if (audio_.empty()) {
                std::fill_n(output.begin() + out, channels_, 0.0f);
                buffering_ = true;
                continue;
            }
            const auto& front = audio_.front().samples;
            const auto index = static_cast<size_t>(offset_);
            const auto mix = static_cast<float>(offset_ - static_cast<double>(index));
            for (unsigned channel = 0; channel < channels_; ++channel) {
                const auto current = index * channels_ + channel;
                const auto next = index + 1 < blockFrames_ ? front[current + channels_] :
                    (audio_.size() > 1 ? audio_[1].samples[channel] : front[current]);
                output[out + channel] = std::lerp(front[current], next, mix);
            }
            offset_ += conversion * (1.0 + rate_);
            if (offset_ >= blockFrames_) {
                audio_.pop_front();
                offset_ -= blockFrames_;
                if (audio_.empty()) offset_ = 0;
            }
        }
    }

    Frame frameNow() {
        std::lock_guard guard(mutex_);
        if (!live_) return {};
        const auto now = Clock::now();
        if (audioAnchor_ && now - audioAnchor_->first <= 250ms) {
            const auto [start, capture] = *audioAnchor_;
            const auto playhead = capture + std::chrono::duration_cast<Microseconds>(now - start).count();
            while (!video_.empty() && video_.front().first < playhead - 250'000) video_.pop_front();
            while (!video_.empty() && video_.front().first <= playhead + 10'000) {
                displayed_ = std::move(video_.front().second);
                displayedAt_ = now;
                video_.pop_front();
            }
        }
        // Keep the last synchronized frame through an audio underrun or a short video gap.
        return now - displayedAt_ < frameHold_ ? displayed_ : Frame{};
    }

    void reset(bool live, const StreamOptions& options = {}) {
        std::lock_guard guard(mutex_);
        live_ = live;
        inputRate_ = options.rateHz();
        blockFrames_ = inputRate_ / 50;
        gain_ = options.gain;
        if (live) {
            channels_ = options.audioChannels;
            const auto buffer = std::clamp(options.bufferMs, 60u, 500u);
            prebufferBlocks_ = (buffer + audioBlockMs - 1) / audioBlockMs;
            maxAudioBlocks_ = prebufferBlocks_ + 5;
            // Allow room for scheduling jitter and the audio/video capture offset.
            maxVideoFrames_ = std::max(12u, ((buffer + 340) * options.fps + 999) / 1000);
            targetAudioFrames_ = (buffer - audioBlockMs / 2) * sampleRate / 1000;
            frameHold_ = std::max(400ms, std::chrono::milliseconds(buffer + 100));
        }
        floatAudio_ = options.floatAudio != 0;
        audio_.clear();
        video_.clear();
        fpsTicks_.clear();
        displayed_ = {};
        audioAnchor_.reset();
        level_ = 0;
        offset_ = 0;
        rate_ = 0;
        buffering_ = true;
    }

    void resetVideo() {
        std::lock_guard guard(mutex_);
        video_.clear();
        fpsTicks_.clear();
    }

    std::pair<unsigned, unsigned> metrics() {
        std::lock_guard guard(mutex_);
        const auto now = Clock::now();
        while (!fpsTicks_.empty() && now - fpsTicks_.front() >= 1s) fpsTicks_.pop_front();
        return {static_cast<unsigned>(fpsTicks_.size()), level_};
    }

private:
    std::mutex mutex_;
    bool live_ = false;
    bool buffering_ = true;
    unsigned inputRate_ = sampleRate;
    unsigned blockFrames_ = audioSamples;
    unsigned gain_ = 100;
    unsigned channels_ = 1;
    bool floatAudio_ = false;
    unsigned prebufferBlocks_ = 3;
    unsigned maxAudioBlocks_ = 8;
    unsigned maxVideoFrames_ = 12;
    unsigned targetAudioFrames_ = 2400;
    std::chrono::milliseconds frameHold_ = 400ms;
    double offset_ = 0;
    double rate_ = 0;
    unsigned level_ = 0;
    std::deque<AudioBlock> audio_;
    std::deque<std::pair<int64_t, Frame>> video_;
    Frame displayed_;
    Clock::time_point displayedAt_{};
    std::optional<std::pair<Clock::time_point, int64_t>> audioAnchor_;
    std::deque<Clock::time_point> fpsTicks_;
};

ComPtr<IMMDevice> cableDevice() {
        ComPtr<IMMDeviceEnumerator> enumerator;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator)),
              L"Windowsのオーディオデバイスを取得できません");
        ComPtr<IMMDeviceCollection> endpoints;
        check(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints),
              L"Windowsのオーディオ出力を検索できません");
        UINT count = 0;
        check(endpoints->GetCount(&count), L"Windowsのオーディオ出力を検索できません");
        ComPtr<IMMDevice> cable;
        for (UINT index = 0; index < count; ++index) {
            ComPtr<IMMDevice> endpoint;
            ComPtr<IPropertyStore> properties;
            PROPVARIANT value{};
            if (SUCCEEDED(endpoints->Item(index, &endpoint)) &&
                SUCCEEDED(endpoint->OpenPropertyStore(STGM_READ, &properties)) &&
                SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) &&
                value.vt == VT_LPWSTR && value.pwszVal) {
                std::wstring_view name(value.pwszVal);
                if (name.starts_with(L"CABLE Input") && (name.size() == 11 || name[11] == L' ')) cable = endpoint;
            }
            PropVariantClear(&value);
            if (cable) break;
        }
        return cable;
}

class AudioOutput {
public:
    explicit AudioOutput(unsigned channels = 1) : channels_(channels) {
        auto cable = cableDevice();
        if (!cable) throw Error{L"VB-CABLEが見つかりません。公式ドライバーを入れて再起動し、CABLE Inputを有効にしてください。"};

        check(cable->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client_), L"CABLE Inputを開けません");
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = static_cast<WORD>(channels_);
        format.nSamplesPerSec = sampleRate;
        format.wBitsPerSample = 32;
        format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
        check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
              AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
              400'000, 0, &format, nullptr), L"CABLE Inputの音声形式を設定できません");
        if (!event_.valid()) throw Error{L"音声イベントを作成できません。"};
        check(client_->SetEventHandle(event_.get()), L"CABLE Inputの音声イベントを設定できません");
        check(client_->GetBufferSize(&capacity_), L"CABLE Inputのバッファを取得できません");
        check(client_->GetService(IID_PPV_ARGS(&render_)), L"CABLE Inputの音声出力を開始できません");
    }

    void run(std::stop_token stop, const std::function<void(std::span<float>, Clock::time_point)>& fill) {
        DWORD taskIndex = 0;
        HANDLE task = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
        struct Cleanup {
            IAudioClient* client;
            HANDLE task;
            ~Cleanup() { client->Stop(); client->Reset(); if (task) AvRevertMmThreadCharacteristics(task); }
        } cleanup{client_.Get(), task};

        check(client_->Start(), L"CABLE Inputの音声出力を開始できません");
        while (!stop.stop_requested()) {
            const DWORD signaled = WaitForSingleObject(event_.get(), 80);
            if (signaled == WAIT_FAILED) throw Error{L"CABLE Inputの音声イベントが失敗しました。"};
            if (signaled == WAIT_TIMEOUT) continue;
            UINT32 padding = 0;
            check(client_->GetCurrentPadding(&padding), L"CABLE Inputとの接続が切れました");
            if (padding >= capacity_) continue;
            BYTE* memory = nullptr;
            const UINT32 frames = capacity_ - padding;
            check(render_->GetBuffer(frames, &memory), L"CABLE Inputの音声バッファを取得できません");
            // GetCurrentPadding on a shared-mode render client reports stream-format frames.
            const auto playAt = Clock::now() + Microseconds(int64_t(padding) * 1'000'000 / sampleRate);
            fill({reinterpret_cast<float*>(memory), frames * channels_}, playAt);
            check(render_->ReleaseBuffer(frames, 0), L"CABLE Inputに音声を書き込めません");
        }
    }

private:
    Handle event_{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    UINT32 capacity_ = 0;
    const unsigned channels_;
};

class Decoder {
public:
    explicit Decoder(const StreamOptions& options = {})
        : sourceWidth_(options.width()), sourceHeight_(options.height()), sourceBytes_(sourceWidth_ * sourceHeight_ * 3 / 2),
          sourceFps_(options.fps) {
        check(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder_)),
              L"Media FoundationのH.264デコーダーを使えません");
        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(decoder_->GetAttributes(&attributes))) attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
        ComPtr<IMFMediaType> type;
        check(MFCreateMediaType(&type), L"H.264のメディア形式を作成できません");
        check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), L"H.264のメディア形式を設定できません");
        check(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264), L"H.264のメディア形式を設定できません");
        check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, sourceWidth_, sourceHeight_), L"H.264のサイズを設定できません");
        check(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, sourceFps_, 1), L"H.264のフレームレートを設定できません");
        check(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), L"H.264の形式を設定できません");
        check(decoder_->SetInputType(0, type.Get(), 0), L"H.264の入力形式を設定できません");
        selectOutput();
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), L"H.264デコーダーを開始できません");
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), L"H.264デコーダーを開始できません");
    }

    void push(const Packet& packet, Playout& playout) {
        ComPtr<IMFMediaBuffer> buffer;
        check(MFCreateMemoryBuffer(static_cast<DWORD>(packet.bytes.size()), &buffer), L"H.264の入力バッファを確保できません");
        BYTE* bytes = nullptr;
        check(buffer->Lock(&bytes, nullptr, nullptr), L"H.264の入力バッファを開けません");
        std::memcpy(bytes, packet.bytes.data(), packet.bytes.size());
        buffer->Unlock();
        check(buffer->SetCurrentLength(static_cast<DWORD>(packet.bytes.size())), L"H.264の入力サイズを設定できません");

        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample), L"H.264入力サンプルを作成できません");
        check(sample->AddBuffer(buffer.Get()), L"H.264入力サンプルを作成できません");
        const auto sampleTime = packet.captureUs * 10;
        check(sample->SetSampleTime(sampleTime), L"映像の時刻を設定できません");
        check(sample->SetSampleDuration(10'000'000 / sourceFps_), L"映像の長さを設定できません");

        HRESULT result = decoder_->ProcessInput(0, sample.Get(), 0);
        if (result == MF_E_NOTACCEPTING) {
            drain(playout);
            result = decoder_->ProcessInput(0, sample.Get(), 0);
        }
        check(result, L"H.264入力を処理できません");
        // The decoder can return an earlier sample after consuming a new packet.
        const auto rotation = packet.type == video90Packet ? Rotation::clockwise :
            packet.type == rotatedVideoPacket ? Rotation::halfTurn :
            packet.type == video270Packet ? Rotation::counterclockwise : Rotation::none;
        rotations_.insert_or_assign(sampleTime, rotation);
        if (rotations_.size() > 128) rotations_.erase(rotations_.begin());
        drain(playout);
    }

private:
    void selectOutput() {
        for (DWORD index = 0; ; ++index) {
            ComPtr<IMFMediaType> type;
            const HRESULT result = decoder_->GetOutputAvailableType(0, index, &type);
            if (result == MF_E_NO_MORE_TYPES) break;
            check(result, L"H.264デコーダーの出力形式を取得できません");
            GUID format{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &format)) || format != MFVideoFormat_NV12) continue;
            UINT32 actualWidth = 0;
            UINT32 actualHeight = 0;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &actualWidth, &actualHeight)) ||
                (actualWidth != sourceWidth_ && actualWidth != ((sourceWidth_ + 15) & ~15u)) ||
                (actualHeight != sourceHeight_ && actualHeight != ((sourceHeight_ + 15) & ~15u))) continue;
            check(decoder_->SetOutputType(0, type.Get(), 0), L"NV12の出力形式を設定できません");
            codedFormat_ = {actualWidth, actualHeight};
            stride_ = MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, actualWidth);
            check(decoder_->GetOutputStreamInfo(0, &output_), L"NV12の出力形式を取得できません");
            return;
        }
        throw Error{L"指定した解像度でNV12映像を出力できません。"};
    }

    void drain(Playout& playout) {
        for (;;) {
            ComPtr<IMFSample> supplied;
            if (!(output_.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
                ComPtr<IMFMediaBuffer> buffer;
                check(MFCreateSample(&supplied), L"NV12出力サンプルを作成できません");
                check(MFCreateMemoryBuffer(std::max(output_.cbSize, codedFormat_.bytes()), &buffer), L"NV12バッファを確保できません");
                check(supplied->AddBuffer(buffer.Get()), L"NV12出力サンプルを作成できません");
            }
            MFT_OUTPUT_DATA_BUFFER data{};
            data.pSample = supplied.Get();
            DWORD status = 0;
            const HRESULT result = decoder_->ProcessOutput(0, 1, &data, &status);
            ComPtr<IMFCollection> events;
            events.Attach(data.pEvents);
            ComPtr<IMFSample> sample;
            if (data.pSample == supplied.Get()) sample = supplied;
            else sample.Attach(data.pSample);
            if (result == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
            if (result == MF_E_TRANSFORM_STREAM_CHANGE) {
                selectOutput();
                continue;
            }
            check(result, L"H.264のデコードに失敗しました");
            if (sample && (data.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) != MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) {
                publish(sample.Get(), playout);
            }
        }
    }

    void publish(IMFSample* sample, Playout& playout) {
        LONGLONG time = 0;
        check(sample->GetSampleTime(&time), L"デコード済み映像に時刻がありません");
        ComPtr<IMFMediaBuffer> buffer;
        check(sample->ConvertToContiguousBuffer(&buffer), L"NV12バッファを取得できません");
        auto frame = std::make_shared<VideoFrame>();
        frame->format = {static_cast<UINT32>(sourceWidth_), static_cast<UINT32>(sourceHeight_)};
        if (const auto metadata = rotations_.extract(time)) frame->rotation = metadata.mapped();
        auto& pixels = frame->pixels;
        pixels.resize(sourceBytes_);
        ComPtr<IMF2DBuffer> buffer2D;
        if (SUCCEEDED(buffer.As(&buffer2D))) {
            if (frame->format == codedFormat_) {
                check(buffer2D->ContiguousCopyTo(pixels.data(), sourceBytes_), L"NV12映像を読み出せません");
            } else {
                codedPixels_.resize(codedFormat_.bytes());
                check(buffer2D->ContiguousCopyTo(codedPixels_.data(), codedFormat_.bytes()), L"NV12映像を読み出せません");
                copyVisible(codedPixels_.data(), codedFormat_.width, pixels);
            }
        } else {
            BYTE* bytes = nullptr;
            DWORD size = 0;
            check(buffer->Lock(&bytes, nullptr, &size), L"NV12バッファを開けません");
            const auto rows = codedFormat_.height + codedFormat_.height / 2;
            if (stride_ < codedFormat_.width || uint64_t(stride_) * rows > size) {
                buffer->Unlock();
                throw Error{L"デコーダーが無効なNV12バッファを返しました。"};
            }
            copyVisible(bytes, stride_, pixels);
            buffer->Unlock();
        }

        playout.pushVideo(time / 10, std::move(frame));
    }

    void copyVisible(const uint8_t* source, DWORD stride, std::span<uint8_t> pixels) const {
        // The decoder can return 1088 coded rows for 1080 visible rows.
        for (DWORD row = 0; row < sourceHeight_; ++row) {
            std::memcpy(pixels.data() + row * sourceWidth_, source + row * stride, sourceWidth_);
        }
        auto* chroma = pixels.data() + sourceWidth_ * sourceHeight_;
        source += stride * codedFormat_.height;
        for (DWORD row = 0; row < sourceHeight_ / 2; ++row) {
            std::memcpy(chroma + row * sourceWidth_, source + row * stride, sourceWidth_);
        }
    }

    ComPtr<IMFTransform> decoder_;
    MFT_OUTPUT_STREAM_INFO output_{};
    VideoFormat codedFormat_{};
    std::vector<uint8_t> codedPixels_;
    DWORD stride_ = 0;
    const DWORD sourceWidth_, sourceHeight_, sourceBytes_, sourceFps_;
    std::map<LONGLONG, Rotation> rotations_;
};

template<unsigned BytesPerPixel>
void fitPlane(const uint8_t* source, uint8_t* dest, VideoFormat input, VideoFormat image,
              UINT32 destStride, Rotation rotation) {
    const auto width = static_cast<ptrdiff_t>(input.width);
    const auto height = static_cast<ptrdiff_t>(input.height);
    const bool sideways = rotation == Rotation::clockwise || rotation == Rotation::counterclockwise;
    ptrdiff_t origin = 0, stepX = 1, stepY = width;
    switch (rotation) {
    case Rotation::clockwise: origin = (height - 1) * width; stepX = -width; stepY = 1; break;
    case Rotation::halfTurn: origin = height * width - 1; stepX = -1; stepY = -width; break;
    case Rotation::counterclockwise: origin = width - 1; stepX = width; stepY = -1; break;
    case Rotation::none: break;
    }
    const auto rotatedWidth = sideways ? height : width;
    const auto rotatedHeight = sideways ? width : height;
    std::array<ptrdiff_t, fullHd.width / BytesPerPixel> columns;
    for (UINT32 x = 0; x < image.width; ++x) columns[x] = x * rotatedWidth / image.width * stepX * BytesPerPixel;
    for (UINT32 y = 0; y < image.height; ++y) {
        const auto* row = source + (origin + y * rotatedHeight / image.height * stepY) * BytesPerPixel;
        auto* output = dest + y * destStride;
        for (UINT32 x = 0; x < image.width; ++x) {
            std::memcpy(output + x * BytesPerPixel, row + columns[x], BytesPerPixel);
        }
    }
}

void fitNv12(const VideoFrame& frame, std::span<uint8_t> canvas, VideoFormat output) {
    const auto [sourceWidth, sourceHeight] = frame.format;
    const auto [outWidth, outHeight] = output;
    const bool sideways = frame.rotation == Rotation::clockwise || frame.rotation == Rotation::counterclockwise;
    const auto width = sideways ? sourceHeight : sourceWidth;
    const auto height = sideways ? sourceWidth : sourceHeight;
    const auto imageWidth = std::min(outWidth, outHeight * width / height) & ~3u;
    const auto imageHeight = std::min(outHeight, outWidth * height / width) & ~3u;
    const auto left = (outWidth - imageWidth) / 2;
    const auto top = (outHeight - imageHeight) / 2;
    if (left || top) blackFrame(canvas, output);
    fitPlane<1>(frame.pixels.data(), canvas.data() + top * outWidth + left,
        frame.format, {imageWidth, imageHeight}, outWidth, frame.rotation);
    fitPlane<2>(frame.pixels.data() + sourceWidth * sourceHeight,
        canvas.data() + (outHeight + top / 2) * outWidth + left,
        {sourceWidth / 2, sourceHeight / 2}, {imageWidth / 2, imageHeight / 2}, outWidth, frame.rotation);
}

class FramePipe {
public:
    explicit FramePipe(Playout& playout) : playout_(playout), pipe_(openPipe()) {
        if (!pipe_.valid()) throw Error{L"カメラの映像パイプを作成できません。Windowsアプリを1つだけ起動してください。"};
        worker_ = std::jthread([this](std::stop_token stop) { serve(stop); });
    }
    void setTest(bool on) { testing_.store(on); }

private:
    static HANDLE openPipe() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return INVALID_HANDLE_VALUE;
        const Handle identity(token);
        DWORD size = 0;
        GetTokenInformation(identity.get(), TokenUser, nullptr, 0, &size);
        if (!size) return INVALID_HANDLE_VALUE;
        std::vector<uint8_t> buffer(size);
        if (!GetTokenInformation(identity.get(), TokenUser, buffer.data(), size, &size)) return INVALID_HANDLE_VALUE;
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return INVALID_HANDLE_VALUE;
        std::wstring acl = L"D:P(A;;GA;;;";
        acl += sid;
        LocalFree(sid);
        // Local Service may read the frame and acknowledge receipt, but cannot create pipe instances.
        acl += L")(A;;0x0012008b;;;LS)";
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
            return INVALID_HANDLE_VALUE;
        }
        SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
        HANDLE pipe = CreateNamedPipeW(videoPipe, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 64 * 1024, 16, 0, &security);
        LocalFree(descriptor);
        return pipe;
    }

    bool waitIo(OVERLAPPED& operation, DWORD& bytes, DWORD timeout) {
        if (WaitForSingleObject(operation.hEvent, timeout) == WAIT_OBJECT_0) {
            return GetOverlappedResult(pipe_.get(), &operation, &bytes, FALSE) != FALSE;
        }
        CancelIoEx(pipe_.get(), &operation);
        // The operation may already have succeeded by the time cancellation reaches it.
        return GetOverlappedResult(pipe_.get(), &operation, &bytes, TRUE) != FALSE;
    }

    void serve(std::stop_token stop) noexcept {
        try {
            const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event.valid()) return;
            std::vector<uint8_t> scratch(fullHd.bytes());
            unsigned step = 0;
            while (!stop.stop_requested()) {
                OVERLAPPED operation{};
                operation.hEvent = event.get();
                ResetEvent(event.get());
                DWORD count = 0;
                if (!ConnectNamedPipe(pipe_.get(), &operation)) {
                    const DWORD error = GetLastError();
                    if (error != ERROR_PIPE_CONNECTED &&
                        (error != ERROR_IO_PENDING || !waitIo(operation, count, 100))) {
                        DisconnectNamedPipe(pipe_.get());
                        continue;
                    }
                }
                uint8_t request = 0;
                ResetEvent(event.get());
                // Older camera sources expect a 720p frame without sending a request.
                if (!ReadFile(pipe_.get(), &request, 1, &count, &operation)) {
                    const DWORD error = GetLastError();
                    if (error != ERROR_IO_PENDING || !waitIo(operation, count, 12)) request = 0;
                }
                const auto format = request == requestFullHd ? fullHd : hd;
                auto canvas = std::span(scratch).first(format.bytes());
                const bool testing = testing_.load();
                const auto current = testing ? Frame{} : playout_.frameNow();
                std::span<const uint8_t> pixels = canvas;
                if (current && current->format == format && current->rotation == Rotation::none) pixels = current->pixels;
                else if (current) fitNv12(*current, canvas, format);
                else if (testing) testFrame(canvas, step++, format);
                else blackFrame(canvas, format);

                ResetEvent(event.get());
                const BOOL written = WriteFile(pipe_.get(), pixels.data(), format.bytes(), &count, &operation);
                if (written || (GetLastError() == ERROR_IO_PENDING && waitIo(operation, count, 60))) {
                    if (count == format.bytes()) {
                        uint8_t ack = 0;
                        ResetEvent(event.get());
                        if (!ReadFile(pipe_.get(), &ack, 1, &count, &operation) && GetLastError() == ERROR_IO_PENDING) {
                            waitIo(operation, count, 40);
                        }
                    }
                }
                DisconnectNamedPipe(pipe_.get());
            }
        } catch (...) {
            // Frame Server receives black when the receiver is unavailable.
        }
    }

    Playout& playout_;
    Handle pipe_;
    std::atomic<bool> testing_{false};
    std::jthread worker_;
};


constexpr uint8_t accepted = 1;
constexpr uint8_t challenge = 2;
constexpr std::array<uint8_t, 5> enrollRequest{'U', 'C', 'P', '2', 11};
constexpr std::array<uint8_t, 5> resumeRequest{'U', 'C', 'P', '2', 12};

PairingKey readPairing(const std::wstring& target) {
    PCREDENTIALW raw = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &raw)) {
        if (GetLastError() == ERROR_NOT_FOUND) {
            throw Error{L"この端末は未登録です。Androidに表示された8桁のコードを入力してください。表示されない場合は「PC登録を解除」を押してください。"};
        }
        throw Error{L"Windowsの資格情報からPC登録を読み出せません。"};
    }
    const std::unique_ptr<CREDENTIALW, decltype(&CredFree)> credential(raw, CredFree);
    PairingKey token{};
    if (credential->CredentialBlobSize != token.size() || !credential->CredentialBlob) {
        throw Error{L"PC登録を読み込めません。Androidで「PC登録を解除」を押し、再登録してください。"};
    }
    std::copy_n(credential->CredentialBlob, token.size(), token.begin());
    return token;
}

void savePairing(const std::wstring& target, PairingKey& token, const std::wstring& name) {
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<wchar_t*>(target.c_str());
    credential.CredentialBlobSize = static_cast<DWORD>(token.size());
    credential.CredentialBlob = token.data();
    credential.UserName = const_cast<wchar_t*>(name.c_str());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&credential, 0)) throw Error{L"Windowsの資格情報にPC登録を保存できません。"};
}

PairingKey signChallenge(PairingKey token, std::span<const uint8_t> nonce) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    const NTSTATUS opened = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (opened < 0) throw Error{L"PC登録の照合を開始できません。"};
    BCRYPT_HASH_HANDLE hash = nullptr;
    PairingKey proof{};
    NTSTATUS status = BCryptCreateHash(algorithm, &hash, nullptr, 0, token.data(), static_cast<ULONG>(token.size()), 0);
    if (status >= 0) status = BCryptHashData(hash, const_cast<PUCHAR>(nonce.data()), static_cast<ULONG>(nonce.size()), 0);
    if (status >= 0) status = BCryptFinishHash(hash, proof.data(), static_cast<ULONG>(proof.size()), 0);
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw Error{L"PC登録を照合できません。"};
    return proof;
}

bool receiveStatus(Socket& socket, uint8_t expected) {
    uint8_t status = 0;
    return socket.receive({&status, 1}) && status == expected;
}

void authenticatePaired(Socket& socket, const PairingKey& token) {
    PairingKey nonce{};
    if (!socket.send(resumeRequest) || !receiveStatus(socket, challenge) || !socket.receive(nonce) ||
        !socket.send(signChallenge(token, nonce)) || !receiveStatus(socket, accepted)) {
        throw Error{L"Android版をv0.9に更新し、「PCからの開始を許可」を押してください。すでに許可済みなら、端末側のペアリングを確認してください。"};
    }
}

void connectPairing(Socket& video, Socket& audio, const Device& device, const std::wstring& code) {
    const auto target = credentialName(device.serial);
    if (code.empty()) {
        const auto token = readPairing(target);
        authenticatePaired(video, token);
        authenticatePaired(audio, token);
        return;
    }

    std::array<uint8_t, 8> pin{};
    std::transform(code.begin(), code.end(), pin.begin(), [](wchar_t digit) { return static_cast<uint8_t>(digit); });
    for (Socket* socket : {&video, &audio}) {
        if (!socket->send(enrollRequest) || !socket->send(pin) || !receiveStatus(*socket, accepted)) {
            throw Error{L"Android版をv0.9に更新し、「配信を開始」で表示された8桁の接続コードを確認してください。"};
        }
    }
    PairingKey token{};
    if (!video.receive(token)) throw Error{L"AndroidからPC登録を受け取れませんでした。"};
    savePairing(target, token, device.name);
    if (!video.send({&accepted, 1}) || !receiveStatus(video, accepted)) {
        throw Error{L"AndroidがPC登録を確認できませんでした。Androidから配信を開始し直してください。"};
    }
}

#include "discovery.inl"

uint8_t configureStream(Socket& socket, const StreamOptions& options, Lens camera, bool& microphone) {
    const std::array<uint8_t, 8> data{
        static_cast<uint8_t>(options.resolution), static_cast<uint8_t>(options.fps), static_cast<uint8_t>(options.bitrate),
        static_cast<uint8_t>(options.audioRate), static_cast<uint8_t>(options.audioMode), static_cast<uint8_t>(camera),
        static_cast<uint8_t>(options.audioChannels), static_cast<uint8_t>(options.floatAudio + (microphone ? 0 : 2))
    };
    if (!socket.send(data) || !receiveStatus(socket, accepted)) {
        throw Error{L"Androidが配信設定を受け付けませんでした。設定とAndroidアプリのバージョンを確認してください。"};
    }
    uint8_t mask = 0;
    if (!socket.receive({&mask, 1}) || (mask & ~allLenses)) {
        throw Error{L"Androidから使えるカメラの一覧を読み取れませんでした。"};
    }
    uint8_t audio = 0;
    if (!socket.receive({&audio, 1}) || audio > 1 || (audio && !microphone))
        throw Error{L"マイク設定を確認できません。"};
    microphone = audio != 0;
    return mask;
}

Lens readLens(const Packet& packet) {
    const auto lens = static_cast<Lens>(packet.bytes[0]);
    if (lens < Lens::front || lens > Lens::telephoto) throw Error{L"Androidのカメラ状態を確認できません。"};
    return lens;
}

} // namespace

struct Bridge::Impl {
    BridgeStatus current{L"Androidで「配信を開始」を押し、一覧から端末を選びます。"};
    mutable std::mutex statusMutex;
    std::map<std::tuple<std::wstring, unsigned, unsigned>, uint8_t> knownCameras;
    mutable std::mutex catalogMutex;
    DeviceList catalog;
    std::atomic<bool> hasCable{false};
    std::atomic<bool> scanning{false};
    std::atomic<Lens> requestedCamera{Lens::phone};
    Playout playout;
    FramePipe pipe{playout};
    std::jthread session;
    std::jthread scanner;

    ~Impl() {
        if (session.joinable()) {
            session.request_stop();
            session.join();
        }
    }

    void setStatus(std::wstring message, bool busy, bool streaming = false) {
        std::lock_guard guard(statusMutex);
        current.message = std::move(message);
        current.busy = busy;
        current.streaming = streaming;
        if (!streaming) {
            current.camera = Lens::phone;
            current.switching = Lens::phone;
            current.cameraMask = 0;
        }
    }

    bool isBusy() const {
        std::lock_guard guard(statusMutex);
        return current.busy;
    }

    void run(std::stop_token externalStop, const Device& device, const StreamOptions& options, Lens camera, const std::wstring& code) {
        ComThread com;
        std::unique_ptr<AudioOutput> audioOutput;
        try { audioOutput = std::make_unique<AudioOutput>(options.audioChannels); }
        catch (const Error&) { /* Continue in camera-only mode. */ }
        bool microphone = audioOutput != nullptr;
        auto decoder = std::make_unique<Decoder>(options);
        if (externalStop.stop_requested()) return;
        std::unique_ptr<Forwarding> forwarding;
        Socket video;
        Socket audio;
        std::stop_source stop;
        std::mutex errorMutex;
        std::wstring error;
        const auto token = stop.get_token();
        const auto cancel = [&] {
            if (stop.request_stop()) {
                video.cancel();
                audio.cancel();
                playout.reset(false);
            }
        };
        const std::stop_callback external{externalStop, cancel};
        if (token.stop_requested()) return;

        if (device.peer) {
            video.connect(37173, device);
            localPair(video, audio, device, [&](std::wstring digits) {
                setStatus(L"確認番号  " + digits + L"\nAndroidと一致したら端末で許可してください。", true);
            });
        } else {
            forwarding = std::make_unique<Forwarding>(device);
            if (token.stop_requested()) return;
            video.connect(forwarding->add(37170));
            audio.connect(forwarding->add(37171));
            connectPairing(video, audio, device, code);
        }
        const uint8_t cameraMask = configureStream(video, options, camera, microphone);
        {
            std::lock_guard guard(statusMutex);
            knownCameras[{device.serial, options.resolution, options.fps}] = cameraMask;
        }
        if (camera != Lens::phone && !(cameraMask & lensBit(camera))) {
            throw Error{L"選択したカメラは現在の解像度・フレームレートで使用できません。"};
        }
        video.receiveTimeout(5000);
        audio.receiveTimeout(750);
        if (token.stop_requested()) return;

        const auto report = [&](const std::wstring& message) {
            std::lock_guard guard(errorMutex);
            if (!token.stop_requested()) {
                error = message;
                cancel();
            }
        };
        const auto runWorker = [&](auto task) {
            try { task(); }
            catch (const Error& failure) { report(failure.message); }
            catch (...) { report(L"映像または音声の処理を続けられません。"); }
        };

        playout.reset(true, options);
        if (token.stop_requested()) {
            playout.reset(false);
            return;
        }
        // Cancel peers before joining if any of the thread constructors throws.
        std::jthread heartbeat, audioInput, playback;
        struct CancelOnExit {
            std::function<void()> callback;
            ~CancelOnExit() { callback(); }
        } onExit{cancel};

        heartbeat = std::jthread([&] {
            runWorker([&] {
                constexpr uint8_t heartbeatByte = 0x48;
                while (!token.stop_requested()) {
                    if (!audio.send({&heartbeatByte, 1})) throw Error{L"接続が切れました。"};
                    const Lens next = requestedCamera.exchange(Lens::phone);
                    if (next != Lens::phone) {
                        const std::array<uint8_t, 2> message{0x4C, static_cast<uint8_t>(next)};
                        if (!audio.send(message)) throw Error{L"カメラの切り替えを送信できません。"};
                    }
                    std::this_thread::sleep_for(150ms);
                }
            });
        });
        audioInput = std::jthread([&] {
            runWorker([&] {
                Packet packet;
                for (DWORD sequence = 0; !token.stop_requested(); ++sequence) {
                    receivePacket(audio, true, sequence, packet, microphone ? options.audioPacketBytes() : 1u);
                    if (microphone) playout.pushAudio(packet);
                    else playout.clockTick(packet.captureUs, options.bufferMs);
                }
            });
        });
        if (microphone) playback = std::jthread([&] {
            runWorker([&] {
                ComThread audioApartment;
                audioOutput->run(token, [&](auto output, auto playAt) { playout.render(output, playAt); });
            });
        });

        runWorker([&] {
            Packet packet;
            Lens activeCamera = Lens::phone;
            for (DWORD sequence = 0; !token.stop_requested(); ++sequence) {
                receivePacket(video, false, sequence, packet);
                if (packet.type == captureErrorPacket) {
                    const auto text = fromUtf8({reinterpret_cast<const char*>(packet.bytes.data()), packet.bytes.size()});
                    throw Error{text.empty() ? L"Androidで指定の画質を使えません。" : text};
                }
                if (packet.type == cameraStartedPacket) {
                    const Lens next = readLens(packet);
                    if (!(cameraMask & lensBit(next))) throw Error{L"Androidのカメラ状態を確認できません。"};
                    if (activeCamera != Lens::phone) {
                        playout.resetVideo();
                        decoder = std::make_unique<Decoder>(options);
                    }
                    activeCamera = next;
                    std::lock_guard guard(statusMutex);
                    current = BridgeStatus{device.name + (microphone ? L" から映像と音声を受信中です。" :
                        audioOutput ? L" 映像のみ。Androidのマイク権限を確認してください。" : L" 映像のみ。マイク設定を確認してください。"), true,
                        0, 0, true, next, Lens::phone, cameraMask};
                } else if (packet.type == cameraRejectedPacket) {
                    const Lens rejected = readLens(packet);
                    std::lock_guard guard(statusMutex);
                    if (current.switching == rejected) current.switching = Lens::phone;
                    current.message = L"この画質ではカメラを切り替えられませんでした。現在のカメラで配信します。";
                } else {
                    decoder->push(packet, playout);
                }
            }
        });
        cancel();
        if (playback.joinable()) playback.join();
        if (audioInput.joinable()) audioInput.join();
        if (heartbeat.joinable()) heartbeat.join();
        if (!error.empty()) throw Error{error};
    }

    void runTest(std::stop_token stop) {
        const auto start = Clock::now();
        pipe.setTest(true);
        try {
            ComThread com;
            AudioOutput output;
            setStatus(L"テスト中。カメラのカラーバーと CABLE Output の音を確認してください。", true);
            std::stop_source renderStop;
            const std::stop_callback canceled{stop, [&] { renderStop.request_stop(); }};
            std::jthread timer([&](std::stop_token finish) {
                while (!finish.stop_requested() && !stop.stop_requested() && Clock::now() - start < 8s) {
                    std::this_thread::sleep_for(40ms);
                }
                renderStop.request_stop();
            });
            uint64_t index = 0;
            output.run(renderStop.get_token(), [&](std::span<float> samples, auto) {
                for (auto& sample : samples) {
                    const double phase = (index++ % sampleRate) * 2.0 * std::numbers::pi * 440 / sampleRate;
                    sample = static_cast<float>(std::sin(phase) * 0.128);
                }
            });
        } catch (const Error& error) {
            setStatus(error.message + L" カメラのカラーバーは表示できます。", true);
            while (!stop.stop_requested() && Clock::now() - start < 8s) std::this_thread::sleep_for(40ms);
            pipe.setTest(false);
            setStatus(error.message, false);
            return;
        }
        pipe.setTest(false);
        setStatus(L"テストが終了しました。", false);
    }
};

Bridge::Bridge() : impl_(std::make_unique<Impl>()) {}
Bridge::~Bridge() = default;

void Bridge::connect(Device device, StreamOptions options, Lens camera, std::wstring code) {
    if (impl_->isBusy()) return;
    if (!device.peer && (!device.paired || !code.empty()) && (code.size() != 8 || !std::all_of(code.begin(), code.end(), [](wchar_t digit) {
            return digit >= L'0' && digit <= L'9';
        }))) {
        impl_->setStatus(L"Androidに表示された8桁の接続コードを入力してください。", false);
        return;
    }
    impl_->setStatus(L"接続を確認しています…", true);
    impl_->requestedCamera.store(Lens::phone);
    impl_->session = std::jthread([this, device = std::move(device), options, camera, code = std::move(code)](std::stop_token stop) {
        try {
            impl_->run(stop, device, options, camera, code);
            impl_->setStatus(L"配信を停止しました。", false);
        } catch (const Error& error) {
            impl_->setStatus(stop.stop_requested() ? L"停止しました。" : error.message, false);
        } catch (...) {
            impl_->setStatus(L"接続を開始できませんでした。", false);
        }
    });
}

void Bridge::selectCamera(Lens camera) {
    if (camera < Lens::front || camera > Lens::telephoto) return;
    std::lock_guard guard(impl_->statusMutex);
    auto& state = impl_->current;
    if (!state.streaming || !(state.cameraMask & lensBit(camera)) ||
        state.camera == camera || state.switching != Lens::phone) return;
    state.switching = camera;
    state.message = L"カメラを切り替えています。";
    impl_->requestedCamera.store(camera);
}

uint8_t Bridge::cameraChoices(const Device& device, const StreamOptions& options) const {
    std::lock_guard guard(impl_->statusMutex);
    const auto found = impl_->knownCameras.find({device.serial, options.resolution, options.fps});
    return found == impl_->knownCameras.end() ? basicLenses : found->second;
}

bool Bridge::cableAvailable() const { return impl_->hasCable.load(); }

void Bridge::refreshDevices(bool adb, std::wstring ip) {
    if (impl_->scanning.exchange(true)) return;
    try {
        impl_->scanner = std::jthread([this, adb, ip = std::move(ip)] {
            try {
                ComThread com;
                try { impl_->hasCable.store(cableDevice() != nullptr); } catch (const Error&) {}
                auto next = adb ? discoverDevices(devices().entries) : discoverLocal(ip);
                std::lock_guard guard(impl_->catalogMutex);
                if (next.entries != impl_->catalog.entries || next.notice != impl_->catalog.notice) {
                    next.revision = impl_->catalog.revision + 1;
                    impl_->catalog = std::move(next);
                }
            } catch (...) {}
            impl_->scanning.store(false);
        });
    } catch (...) {
        impl_->scanning.store(false);
    }
}

DeviceList Bridge::devices() const {
    std::lock_guard guard(impl_->catalogMutex);
    return impl_->catalog;
}

void Bridge::test() {
    if (impl_->isBusy()) return;
    impl_->setStatus(L"テストを準備しています…", true);
    impl_->session = std::jthread([this](std::stop_token stop) {
        try {
            impl_->runTest(stop);
        } catch (...) {
            impl_->pipe.setTest(false);
            impl_->setStatus(L"出力のテストを続けられませんでした。", false);
        }
    });
}

void Bridge::disconnect() {
    if (impl_->session.joinable()) impl_->session.request_stop();
}

BridgeStatus Bridge::status() const {
    BridgeStatus status;
    {
        std::lock_guard guard(impl_->statusMutex);
        status = impl_->current;
    }
    const auto [fpsValue, level] = impl_->playout.metrics();
    status.fps = fpsValue;
    status.level = level;
    return status;
}

} // namespace usb_camera
