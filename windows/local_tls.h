#pragma once
// Windows Schannel, TLS 1.2 ECDHE-ECDSA/AES-GCM. The application authenticates
// the self-signed phone certificate via user comparison or a paired secret.
#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS
#include <winternl.h>
#include <security.h>
#include <schannel.h>
#include <wincrypt.h>
#include <iphlpapi.h>

namespace usb_camera {
namespace {

using PairingKey = std::array<uint8_t, 32>;

PairingKey sha256(std::span<const uint8_t> bytes) {
    PairingKey result{};
    DWORD count = static_cast<DWORD>(result.size());
    if (!CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr, bytes.data(),
                               static_cast<DWORD>(bytes.size()), result.data(), &count))
        throw Error{L"証明書を確認できません。"};
    return result;
}

PairingKey randomBytes() {
    PairingKey bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) throw Error{L"接続を保護できません。"};
    return bytes;
}

class LocalTls {
    SOCKET socket_;
    CredHandle cred_{};
    CtxtHandle context_{};
    SecPkgContext_StreamSizes sizes_{};
    std::array<uint8_t, 65536> input_{};
    ULONG used_ = 0;
    std::vector<uint8_t> plain_;
    size_t offset_ = 0;

    bool readMore() {
        if (used_ >= input_.size()) return false;
        const int n = recv(socket_, reinterpret_cast<char*>(input_.data() + used_),
                           static_cast<int>(input_.size() - used_), 0);
        if (n <= 0) return false;
        used_ += n;
        return true;
    }
    void keep(ULONG bytes) {
        if (bytes > used_) throw Error{L"TLS受信エラー"};
        if (bytes) std::memmove(input_.data(), input_.data() + used_ - bytes, bytes);
        used_ = bytes;
    }
    bool writeAll(const void* bytes, ULONG count) {
        auto ptr = static_cast<const char*>(bytes);
        while (count) {
            int n = ::send(socket_, ptr, static_cast<int>(count), 0);
            if (n <= 0) return false;
            ptr += n;
            count -= n;
        }
        return true;
    }
    bool decrypt() {
        for (;;) {
            if (!used_ && !readMore()) return false;
            SecBuffer buffers[4] = {{used_, SECBUFFER_DATA, input_.data()}};
            SecBufferDesc desc{SECBUFFER_VERSION, 4, buffers};
            auto status = DecryptMessage(&context_, &desc, 0, nullptr);
            if (status == SEC_E_INCOMPLETE_MESSAGE) {
                if (!readMore()) return false;
                continue;
            }
            if (status != SEC_E_OK) return false;
            ULONG extra = 0;
            plain_.clear();
            offset_ = 0;
            for (auto& buf : buffers) {
                if (buf.BufferType == SECBUFFER_EXTRA) extra = buf.cbBuffer;
                if (buf.BufferType == SECBUFFER_DATA && buf.cbBuffer) {
                    auto data = static_cast<const uint8_t*>(buf.pvBuffer);
                    plain_.assign(data, data + buf.cbBuffer);
                }
            }
            keep(extra);
            if (!plain_.empty()) return true;
        }
    }
public:
    PairingKey fingerprint{};
    explicit LocalTls(SOCKET socket) : socket_(socket) {
        SecInvalidateHandle(&cred_);
        SecInvalidateHandle(&context_);
    }
    ~LocalTls() {
        if (SecIsValidHandle(&context_)) DeleteSecurityContext(&context_);
        if (SecIsValidHandle(&cred_)) FreeCredentialsHandle(&cred_);
    }
    void handshake() {
        const Error failed{L"暗号化接続が途切れました。Androidで配信を開始し直してください。"};
        TLS_PARAMETERS params{};
        params.grbitDisabledProtocols = SP_PROT_TLS1_3_CLIENT | SP_PROT_TLS1_1_CLIENT | SP_PROT_TLS1_CLIENT;
        SCH_CREDENTIALS config{};
        config.dwVersion = SCH_CREDENTIALS_VERSION;
        config.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
        config.cTlsParameters = 1;
        config.pTlsParameters = &params;
        auto acquisition = AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
            nullptr, &config, nullptr, nullptr, &cred_, nullptr);
        check(acquisition, L"TLSを初期化できません");
        const ULONG flags = ISC_REQ_STREAM | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY |
            ISC_REQ_REPLAY_DETECT | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_MANUAL_CRED_VALIDATION | ISC_REQ_USE_SUPPLIED_CREDS;
        bool first = true;
        auto deadline = Clock::now() + 6s;
        for (;;) {
            if (Clock::now() > deadline) throw failed;
            SecBuffer in[2] = {{used_, SECBUFFER_TOKEN, input_.data()}};
            SecBuffer out{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc id{SECBUFFER_VERSION, 2, in}, od{SECBUFFER_VERSION, 1, &out};
            ULONG attributes{};
            auto result = InitializeSecurityContextW(&cred_, first ? nullptr : &context_, nullptr,
                flags, 0, SECURITY_NATIVE_DREP, first ? nullptr : &id, 0, &context_, &od, &attributes, nullptr);
            bool sent = !out.cbBuffer || writeAll(out.pvBuffer, out.cbBuffer);
            if (out.pvBuffer) FreeContextBuffer(out.pvBuffer);
            if (!sent) throw failed;
            first = false;
            if (result == SEC_E_INCOMPLETE_MESSAGE) {
                if (!readMore()) throw failed;
                continue;
            }
            keep(in[1].BufferType == SECBUFFER_EXTRA ? in[1].cbBuffer : 0);
            if (result == SEC_E_OK) break;
            check(result, L"TLS接続に失敗しました");
            if (result != SEC_I_CONTINUE_NEEDED || (!used_ && !readMore())) throw failed;
        }
        PCCERT_CONTEXT cert = nullptr;
        check(QueryContextAttributesW(&context_, SECPKG_ATTR_STREAM_SIZES, &sizes_), L"TLSデータ長を確認できません");
        check(QueryContextAttributesW(&context_, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert), L"端末の証明書を取得できません");
        if (!cert) throw failed;
        const std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)> guard(cert, CertFreeCertificateContext);
        fingerprint = sha256({cert->pbCertEncoded, cert->cbCertEncoded});
    }
    bool receive(std::span<uint8_t> data) {
        while (!data.empty()) {
            if (offset_ == plain_.size() && !decrypt()) return false;
            const auto n = std::min(plain_.size() - offset_, data.size());
            std::memcpy(data.data(), plain_.data() + offset_, n);
            offset_ += n;
            data = data.subspan(n);
        }
        return true;
    }
    bool send(std::span<const uint8_t> data) {
        if (data.size() > sizes_.cbMaximumMessage) return false;
        auto size = static_cast<ULONG>(data.size());
        std::vector<uint8_t> bytes(sizes_.cbHeader + size + sizes_.cbTrailer);
        auto body = bytes.data() + sizes_.cbHeader;
        std::memcpy(body, data.data(), size);
        SecBuffer parts[4] = {{sizes_.cbHeader, SECBUFFER_STREAM_HEADER, bytes.data()},
            {size, SECBUFFER_DATA, body}, {sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, body + size}};
        SecBufferDesc desc{SECBUFFER_VERSION, 4, parts};
        return EncryptMessage(&context_, 0, &desc, 0) == SEC_E_OK &&
            writeAll(bytes.data(), parts[0].cbBuffer + parts[1].cbBuffer + parts[2].cbBuffer);
    }
};
} // namespace
} // namespace usb_camera
