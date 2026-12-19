#include "quality.h"
#include "quality_ids.h"

#include <algorithm>
#include <array>
#include <span>

namespace usb_camera {
namespace {

constexpr wchar_t registryPath[] = LR"(Software\AndroidUsbCamera)";
constexpr wchar_t registryValue[] = L"StreamQuality1";

struct Choice {
    unsigned value;
    const wchar_t* label;
};

constexpr Choice sizes[] = {{2, L"1920 × 1080（16:9）"}, {1, L"1280 × 720（16:9）"}, {0, L"640 × 480（4:3）"}};
constexpr Choice rates[] = {{15, L"15 fps"}, {30, L"30 fps"}};
constexpr Choice bitrates[] = {{1, L"1 Mbps"}, {2, L"2 Mbps"}, {3, L"3 Mbps"}, {5, L"5 Mbps"},
                               {8, L"8 Mbps"}, {12, L"12 Mbps"}, {16, L"16 Mbps"}};
constexpr Choice sampling[] = {{16, L"16 kHz"}, {24, L"24 kHz"}, {48, L"48 kHz"}};
constexpr Choice processing[] = {{0, L"標準"}, {1, L"通話向け"}, {2, L"加工を抑える"}};
constexpr Choice channels[] = {{1, L"モノラル"}, {2, L"ステレオ"}};
constexpr Choice encodings[] = {{0, L"16ビット PCM"}, {1, L"32ビット浮動小数点 PCM"}};
constexpr Choice buffers[] = {{60, L"60 ms（標準）"}, {120, L"120 ms"}, {200, L"200 ms"},
                              {320, L"320 ms"}, {500, L"500 ms"}};
constexpr Choice gain[] = {{0, L"0%"}, {50, L"50%"}, {75, L"75%"}, {100, L"100%"},
                           {125, L"125%"}, {150, L"150%"}, {200, L"200%"}};

struct Field {
    int control;
    unsigned StreamOptions::* member;
    std::span<const Choice> choices;
};

constexpr Field fields[] = {
    {IDC_VIDEO_SIZE, &StreamOptions::resolution, sizes},
    {IDC_VIDEO_FPS, &StreamOptions::fps, rates},
    {IDC_VIDEO_BITRATE, &StreamOptions::bitrate, bitrates},
    {IDC_AUDIO_RATE, &StreamOptions::audioRate, sampling},
    {IDC_AUDIO_MODE, &StreamOptions::audioMode, processing},
    {IDC_AUDIO_GAIN, &StreamOptions::gain, gain},
    {IDC_AUDIO_CHANNELS, &StreamOptions::audioChannels, channels},
    {IDC_AUDIO_ENCODING, &StreamOptions::floatAudio, encodings},
    {IDC_RECEIVE_BUFFER, &StreamOptions::bufferMs, buffers}
};

void selectChoices(HWND dialog, const StreamOptions& options) {
    for (const auto& field : fields) {
        const auto choice = std::ranges::find(field.choices, options.*field.member, &Choice::value);
        const auto index = std::distance(field.choices.begin(), choice);
        SendDlgItemMessageW(dialog, field.control, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
    }
}

bool saveQuality(const StreamOptions& options) {
    std::array<DWORD, std::size(fields)> stored{};
    for (size_t i = 0; i < std::size(fields); ++i) stored[i] = options.*fields[i].member;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, registryPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const LONG result = RegSetValueExW(key, registryValue, 0, REG_BINARY,
        reinterpret_cast<const BYTE*>(stored.data()), static_cast<DWORD>(sizeof(stored)));
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

INT_PTR CALLBACK qualityProc(HWND dialog, UINT message, WPARAM command, LPARAM data) {
    if (message == WM_INITDIALOG) {
        auto* options = reinterpret_cast<StreamOptions*>(data);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(options));
        for (const auto& field : fields) {
            for (const auto& choice : field.choices) {
                SendDlgItemMessageW(dialog, field.control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(choice.label));
            }
        }
        selectChoices(dialog, *options);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(command) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(command) == IDC_DEFAULTS) {
        selectChoices(dialog, StreamOptions{});
        return TRUE;
    }
    if (LOWORD(command) == IDOK) {
        auto& options = *reinterpret_cast<StreamOptions*>(GetWindowLongPtrW(dialog, DWLP_USER));
        for (const auto& field : fields) {
            const auto index = static_cast<size_t>(SendDlgItemMessageW(dialog, field.control, CB_GETCURSEL, 0, 0));
            if (index < field.choices.size()) options.*field.member = field.choices[index].value;
        }
        if (!saveQuality(options)) {
            MessageBoxW(dialog, L"設定を保存できなかったため、アプリを起動している間だけ適用されます。",
                L"画質・音質の詳細設定", MB_OK | MB_ICONWARNING);
        }
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    return FALSE;
}

} // namespace

StreamOptions loadQuality() {
    StreamOptions options;
    std::array<DWORD, std::size(fields)> stored{};
    DWORD bytes = static_cast<DWORD>(sizeof(stored));
    if (RegGetValueW(HKEY_CURRENT_USER, registryPath, registryValue, RRF_RT_REG_BINARY,
        nullptr, stored.data(), &bytes) == ERROR_SUCCESS &&
        (bytes == 6 * sizeof(DWORD) || bytes == 8 * sizeof(DWORD) || bytes == sizeof(stored))) {
        for (size_t i = 0; i < bytes / sizeof(DWORD); ++i) {
            if (std::ranges::find(fields[i].choices, stored[i], &Choice::value) != fields[i].choices.end()) {
                options.*fields[i].member = stored[i];
            }
        }
    }
    return options;
}

void showQualityDialog(HWND owner, StreamOptions& options) {
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_STREAM_QUALITY),
        owner, qualityProc, reinterpret_cast<LPARAM>(&options)) == -1) {
        MessageBoxW(owner, L"画質・音質の設定画面を開けませんでした。", L"Android USBカメラ", MB_OK | MB_ICONERROR);
    }
}

std::wstring qualitySummary(const StreamOptions& options) {
    return std::to_wstring(options.height()) + L"p / " + std::to_wstring(options.fps) + L" fps / " +
        std::to_wstring(options.bitrate) + L" Mbps  ·  " + std::to_wstring(options.audioRate) + L" kHz";
}

} // namespace usb_camera
