#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <span>

namespace usb_camera {

struct VideoFormat {
    UINT32 width;
    UINT32 height;
    constexpr DWORD bytes() const { return width * height * 3 / 2; }
    constexpr bool operator==(const VideoFormat&) const = default;
};

inline constexpr VideoFormat hd{1280, 720};
inline constexpr VideoFormat fullHd{1920, 1080};
inline constexpr DWORD fps = 30;
inline constexpr uint8_t requestHd = 0x31;
inline constexpr uint8_t requestFullHd = 0x32;
inline constexpr DWORD sampleRate = 48000;
inline constexpr DWORD audioSamples = sampleRate / 50;
inline constexpr DWORD packetMagic = 0x55434131; // UCA1
inline constexpr DWORD videoPacket = 1;
inline constexpr DWORD audioPacket = 2;
inline constexpr DWORD rotatedVideoPacket = 3;
inline constexpr DWORD cameraStartedPacket = 4;
inline constexpr DWORD cameraRejectedPacket = 5;
inline constexpr DWORD captureErrorPacket = 6;
inline constexpr DWORD video90Packet = 7;
inline constexpr DWORD video270Packet = 8;
inline constexpr DWORD maxVideoPacket = 2 * 1024 * 1024;
inline constexpr wchar_t cameraClsidText[] = L"{531A4D80-4BCE-45B9-A0DF-4213A67B4825}";
inline constexpr GUID cameraClsid =
    {0x531a4d80, 0x4bce, 0x45b9, {0xa0, 0xdf, 0x42, 0x13, 0xa6, 0x7b, 0x48, 0x25}};
inline constexpr wchar_t videoPipe[] = LR"(\\.\pipe\AndroidUsbCamera.531A4D80)";

inline void blackFrame(std::span<uint8_t> pixels, VideoFormat format = hd) {
    const DWORD lumaSize = format.width * format.height;
    std::fill_n(pixels.begin(), lumaSize, uint8_t{16});
    std::fill(pixels.begin() + lumaSize, pixels.end(), uint8_t{128});
}

inline void testFrame(std::span<uint8_t> pixels, uint32_t step, VideoFormat format = hd) {
    const auto [width, height] = format;
    static constexpr uint8_t luma[] = {180, 168, 145, 133, 91, 77, 53, 40};
    static constexpr uint8_t chroma[][2] = {
        {128, 128}, {44, 136}, {147, 44}, {63, 52},
        {193, 204}, {109, 212}, {212, 120}, {128, 128}
    };
    for (DWORD bar = 0; bar < 8; ++bar) {
        for (DWORD y = 0; y < height; ++y) {
            std::fill_n(pixels.begin() + y * width + bar * width / 8, width / 8, luma[bar]);
        }
    }
    for (DWORD y = 0; y < height / 2; ++y) {
        for (DWORD x = 0; x < width; x += 2) {
            const size_t offset = width * height + y * width + x;
            const DWORD bar = x * 8 / width;
            pixels[offset] = chroma[bar][0];
            pixels[offset + 1] = chroma[bar][1];
        }
    }
    const DWORD marker = (step * 13u) % (width - 60);
    for (DWORD y = height - 75; y < height - 15; ++y) {
        std::fill_n(pixels.begin() + y * width + marker, 60, uint8_t{235});
    }
}

} // namespace usb_camera
