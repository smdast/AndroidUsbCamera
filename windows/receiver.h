#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace usb_camera {

enum class UsbState { disconnected, unauthorized, connected };
enum class Lens : uint8_t { phone, front, back, wide, ultrawide, telephoto };

constexpr uint8_t lensBit(Lens lens) {
    return static_cast<uint8_t>(1u << static_cast<unsigned>(lens));
}

inline constexpr uint8_t basicLenses = lensBit(Lens::front) | lensBit(Lens::back);
inline constexpr uint8_t allLenses = basicLenses | lensBit(Lens::wide) | lensBit(Lens::ultrawide) | lensBit(Lens::telephoto);

struct StreamOptions {
    unsigned resolution = 1;
    unsigned fps = 30;
    unsigned bitrate = 3;
    unsigned audioRate = 48;
    unsigned audioMode = 0;
    unsigned gain = 100;
    unsigned audioChannels = 1;
    unsigned floatAudio = 0;
    unsigned bufferMs = 60;

    unsigned width() const { return resolution == 0 ? 640 : resolution == 2 ? 1920 : 1280; }
    unsigned height() const { return resolution == 0 ? 480 : resolution == 2 ? 1080 : 720; }
    unsigned rateHz() const { return audioRate * 1000; }
    unsigned audioPacketBytes() const { return (rateHz() / 50) * audioChannels * (floatAudio ? 4 : 2); }
};

struct Device {
    std::wstring serial;
    std::wstring name;
    std::wstring transport;
    UsbState usb = UsbState::disconnected;
    bool paired = false;
    uint32_t peer = 0;
    uint32_t local = 0;
    bool tether = false;
    bool foreign = false;
    uint32_t adapter = 0;
    bool operator==(const Device&) const = default;
};

struct DeviceList {
    std::vector<Device> entries;
    std::wstring notice;
    unsigned revision = 0;
};

struct BridgeStatus {
    std::wstring message;
    bool busy = false;
    unsigned fps = 0;
    unsigned level = 0;
    bool streaming = false;
    Lens camera = Lens::phone;
    Lens switching = Lens::phone;
    uint8_t cameraMask = 0;
};

class Bridge {
public:
    Bridge();
    ~Bridge();
    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    void connect(Device device, StreamOptions options, Lens camera, std::wstring code = {});
    void selectCamera(Lens camera);
    uint8_t cameraChoices(const Device& device, const StreamOptions& options) const;
    void refreshDevices(bool adb = false, std::wstring ip = {});
    bool cableAvailable() const;
    DeviceList devices() const;
    void test();
    void disconnect();
    BridgeStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace usb_camera
