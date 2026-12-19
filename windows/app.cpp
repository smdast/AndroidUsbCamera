#include <winsock2.h>
#include "shared.h"
#include "receiver.h"
#include "quality.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <array>
#include <filesystem>
#include <limits>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace usb_camera;
using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t appTitle[] = L"Android USBカメラ";
constexpr wchar_t className[] = L"AndroidUsbCameraReceiver";
constexpr UINT trayMessage = WM_APP + 1;
constexpr UINT reopenMessage = WM_APP + 2;
constexpr UINT_PTR timerId = 1;

enum Field {
    heading = 200, subheading, qualityButton, audioSetup, qualityText, listTitle, modeButton, ipEdit, findButton, deviceList, refreshButton, codeLabel, codeEdit, pairButton, deviceHint,
    statusTitle, statusHeading, statusMessage, cameraLabel, cameraSelect, fpsLabel, fpsValue, micLabel, micValue, streamButton, testButton,
    outputCamera, outputMic, trayHint, trayOpen, trayStop, trayExit, fieldCount
};
constexpr size_t fieldIndex(Field field) { return static_cast<size_t>(field - heading); }

struct Theme {
    COLORREF canvas = RGB(239, 244, 248);
    COLORREF surface = RGB(255, 255, 255);
    COLORREF border = RGB(217, 227, 236);
    COLORREF ink = RGB(19, 42, 61);
    COLORREF muted = RGB(77, 98, 116);
    COLORREF console = RGB(19, 43, 64);
    COLORREF consoleText = RGB(214, 227, 238);
    COLORREF consoleAccent = RGB(127, 231, 200);
    COLORREF blue = RGB(21, 95, 179);
    COLORREF red = RGB(166, 45, 67);
    COLORREF white = RGB(255, 255, 255);

    Theme() {
        HIGHCONTRASTW contrast{sizeof(contrast)};
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
            (contrast.dwFlags & HCF_HIGHCONTRASTON)) {
            canvas = surface = console = GetSysColor(COLOR_WINDOW);
            border = ink = muted = consoleText = consoleAccent = GetSysColor(COLOR_WINDOWTEXT);
            blue = red = GetSysColor(COLOR_HIGHLIGHT);
            white = GetSysColor(COLOR_HIGHLIGHTTEXT);
        }
    }

    std::array<HBRUSH, 3> brushes() const {
        return {CreateSolidBrush(canvas), CreateSolidBrush(surface), CreateSolidBrush(console)};
    }
};

HICON createCameraIcon() {
    constexpr int size = 32;
    BITMAPINFO bitmap{};
    bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap.bmiHeader.biWidth = size;
    bitmap.bmiHeader.biHeight = -size;
    bitmap.bmiHeader.biPlanes = 1;
    bitmap.bmiHeader.biBitCount = 32;
    bitmap.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    const HBITMAP color = CreateDIBSection(nullptr, &bitmap, DIB_RGB_COLORS, &pixels, nullptr, 0);
    std::array<uint8_t, 128> transparent{};
    const HBITMAP mask = CreateBitmap(size, size, 1, 1, transparent.data());
    HICON icon = nullptr;
    if (color && mask) {
        auto* rgba = static_cast<uint32_t*>(pixels);
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const int dx = x * 2 - 31;
                const int dy = y * 2 - 31;
                uint32_t pixel = dx * dx + dy * dy <= 30 * 30 ? 0xFF1A5672 : 0;
                const bool body = x >= 7 && x <= 24 && y >= 11 && y <= 23;
                const bool top = x >= 12 && x <= 19 && y == 10;
                const bool lens = dx * dx + (dy - 2) * (dy - 2) <= 8 * 8;
                if ((body || top) && !lens) pixel = 0xFFFFFFFF;
                rgba[y * size + x] = pixel;
            }
        }
        ICONINFO info{TRUE, 0, 0, mask, color};
        icon = CreateIconIndirect(&info);
    }
    if (color) DeleteObject(color);
    if (mask) DeleteObject(mask);
    return icon;
}

void solidRounded(HDC paint, RECT box, COLORREF fill, COLORREF stroke, int radius) {
    const HBRUSH brush = CreateSolidBrush(fill);
    const HPEN pen = CreatePen(PS_SOLID, 1, stroke);
    const auto oldBrush = SelectObject(paint, brush);
    const auto oldPen = SelectObject(paint, pen);
    RoundRect(paint, box.left, box.top, box.right, box.bottom, radius, radius);
    SelectObject(paint, oldBrush);
    SelectObject(paint, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void setText(HWND handle, const std::wstring& text) {
    const auto size = static_cast<size_t>(GetWindowTextLengthW(handle));
    if (size == text.size()) {
        std::wstring old(size + 1, L'\0');
        GetWindowTextW(handle, old.data(), static_cast<int>(old.size()));
        old.resize(size);
        if (old == text) return;
    }
    SetWindowTextW(handle, text.c_str());
}

struct App {
    Bridge bridge;
    Theme theme;
    std::array<HBRUSH, 3> brushes = theme.brushes();
    std::array<HWND, fieldIndex(fieldCount)> fields{};
    std::array<HFONT, 5> fonts{};
    HWND window = nullptr;
    HICON icon = createCameraIcon();
    HIMAGELIST rows = nullptr;
    UINT dpi = 96;
    UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    RECT leftCard{}, rightCard{};
    DeviceList catalog;
    BridgeStatus state;
    StreamOptions quality = loadQuality();
    Lens initialCamera = Lens::phone;
    uint8_t shownCameras = 0;
    DWORD lastScan = 0;
    bool rebuilding = false;
    bool adb = false;
    std::wstring manualIp;
    bool tray = false;
    int trayState = -1;

    ~App() {
        if (rows) ImageList_Destroy(rows);
        for (auto font : fonts) if (font) DeleteObject(font);
        for (auto brush : brushes) if (brush) DeleteObject(brush);
        if (icon) DestroyIcon(icon);
    }

    HWND field(Field id) const { return fields[fieldIndex(id)]; }
    int dp(int value) const { return MulDiv(value, static_cast<int>(dpi), 96); }
    int dip(int value) const { return MulDiv(value, 96, static_cast<int>(dpi)); }

    void makeFonts() {
        const auto old = fonts;
        constexpr int heights[] = {15, 30, 19, 24, 13};
        constexpr int weights[] = {FW_NORMAL, FW_SEMIBOLD, FW_SEMIBOLD, FW_SEMIBOLD, FW_NORMAL};
        for (size_t i = 0; i < fonts.size(); ++i) {
            fonts[i] = CreateFontW(-dp(heights[i]), 0, 0, 0, weights[i], FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH, L"Segoe UI");
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            if (!fields[i]) continue;
            const auto id = static_cast<Field>(i + heading);
            const unsigned index = id == heading ? 1u : (id == listTitle || id == statusHeading) ? 2u :
                (id == fpsValue || id == micValue) ? 3u :
                (id == subheading || id == qualityText || id == statusTitle || id == codeLabel || id == deviceHint ||
                 id == outputCamera || id == outputMic || id == trayHint) ? 4u : 0u;
            SendMessageW(fields[i], WM_SETFONT, reinterpret_cast<WPARAM>(fonts[index]), TRUE);
        }
        for (auto font : old) if (font) DeleteObject(font);
        const HIMAGELIST previous = rows;
        rows = ImageList_Create(1, dp(34), ILC_COLOR32, 1, 0);
        if (rows) ListView_SetImageList(field(deviceList), rows, LVSIL_SMALL);
        if (previous) ImageList_Destroy(previous);
    }

    bool create() {
        const auto add = [this](Field id, const wchar_t* classType, const wchar_t* title, DWORD style = 0, DWORD extra = 0) {
            const HWND control = CreateWindowExW(extra, classType, title, WS_CHILD | WS_VISIBLE | style,
                0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
            fields[fieldIndex(id)] = control;
        };
        const auto button = [&](Field id, const wchar_t* title) {
            add(id, WC_BUTTONW, title, WS_TABSTOP | BS_OWNERDRAW);
        };
        const auto label = [&](Field id, const wchar_t* title) { add(id, WC_STATICW, title, SS_NOPREFIX); };
        label(heading, appTitle);
        label(subheading, L"同じWi-FiまたはUSBテザリングで接続");
        button(qualityButton, L"画質・音質設定");
        button(audioSetup, L"マイク設定");
        add(qualityText, WC_STATICW, L"", SS_RIGHT | SS_NOPREFIX);
        label(listTitle, L"接続端末");
        button(modeButton, L"ADBに切替");
        add(ipEdit, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE);
        SendMessageW(field(ipEdit), EM_SETLIMITTEXT, 15, 0);
        SendMessageW(field(ipEdit), EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(dp(8), dp(8)));
        SendMessageW(field(ipEdit), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"例 192.168.1.5"));
        button(findButton, L"IPで検索");
        button(refreshButton, L"一覧を更新");
        add(deviceList, WC_LISTVIEWW, L"接続端末", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL |
            LVS_SHOWSELALWAYS | LVS_NOSORTHEADER | LVS_SHAREIMAGELISTS);
        label(codeLabel, L"初回・再登録用コード");
        add(codeEdit, WC_EDITW, L"", WS_TABSTOP | ES_NUMBER | ES_PASSWORD | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE);
        button(pairButton, L"登録して開始");
        label(deviceHint, L"Androidアプリで接続方法を選び、配信を開始します。");
        label(statusTitle, L"配信状況");
        label(statusHeading, L"待機中");
        label(statusMessage, L"");
        label(cameraLabel, L"カメラ");
        add(cameraSelect, WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL);
        label(fpsLabel, L"受信映像");
        label(fpsValue, L"0 fps");
        label(micLabel, L"マイク入力");
        label(micValue, L"0 %");
        button(streamButton, L"配信を開始");
        button(testButton, L"出力テスト");
        label(outputCamera, L"カメラ  Android USB Camera (Windows Virtual Camera)");
        label(outputMic, L"マイク  CABLE Output");
        label(trayHint, L"×で閉じると通知領域に常駐");
        for (size_t i = 0; i <= fieldIndex(trayHint); ++i) if (!fields[i]) return false;
        SendMessageW(field(codeEdit), EM_SETLIMITTEXT, 8, 0);
        SendMessageW(field(codeEdit), EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(dp(8), dp(8)));
        SendMessageW(field(codeEdit), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"8桁のコード"));

        const HWND list = field(deviceList);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP);
        ListView_SetBkColor(list, theme.surface);
        ListView_SetTextBkColor(list, theme.surface);
        ListView_SetTextColor(list, theme.ink);
        SetWindowTheme(list, L"Explorer", nullptr);
        const wchar_t* columns[] = {L"デバイス", L"接続", L"ペアリング"};
        for (int i = 0; i < static_cast<int>(std::size(columns)); ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            column.pszText = const_cast<wchar_t*>(columns[i]);
            column.cx = dp(110);
            column.iSubItem = i;
            ListView_InsertColumn(list, i, &column);
        }
        makeFonts();
        layout();
        addTray();
        scan();
        refresh();
        SetTimer(window, timerId, 250, nullptr);
        return true;
    }

    void layout() {
        RECT client{};
        GetClientRect(window, &client);
        const int width = dip(client.right);
        const int height = dip(client.bottom);
        const int pad = 26;
        const int top = 104;
        const int cardEnd = std::max(top + 353, height - 69);
        const int rightWidth = std::clamp(width * 37 / 100, 300, 426);
        const int split = width - pad - rightWidth - 18;
        const int leftInside = pad + 19;
        const int listWidth = std::max(290, split - leftInside - 19);
        const int rightInside = split + 18 + 20;
        const int rightInnerWidth = rightWidth - 40;
        const auto box = [this](int x, int y, int w, int h) { return RECT{dp(x), dp(y), dp(x + w), dp(y + h)}; };
        leftCard = box(pad, top, split - pad, cardEnd - top);
        rightCard = box(split + 18, top, rightWidth, cardEnd - top);
        const auto move = [&](Field id, int x, int y, int w, int h) {
            MoveWindow(field(id), dp(x), dp(y), dp(w), dp(h), TRUE);
        };
        move(heading, 80, 21, width - 396, 39);
        move(audioSetup, width - pad - 296, 20, 130, 38);
        move(subheading, 81, 64, width - 406, 24);
        move(qualityButton, width - pad - 156, 20, 156, 38);
        move(qualityText, width - pad - 306, 64, 306, 22);
        move(listTitle, leftInside, top + 20, listWidth - 222, 30);
        move(modeButton, leftInside + listWidth - 214, top + 15, 102, 37);
        move(refreshButton, leftInside + listWidth - 104, top + 15, 104, 37);
        move(deviceList, leftInside, top + 64, listWidth, std::max(102, cardEnd - top - 183));
        const int statusWidth = std::max(90, listWidth / 5);
        ListView_SetColumnWidth(field(deviceList), 0, dp(listWidth - statusWidth * 2 - 5));
        ListView_SetColumnWidth(field(deviceList), 1, dp(statusWidth));
        ListView_SetColumnWidth(field(deviceList), 2, dp(statusWidth - 10));
        move(codeLabel, leftInside, cardEnd - 108, listWidth, 23);
        move(codeEdit, leftInside, cardEnd - 82, 154, 35);
        move(pairButton, leftInside + 167, cardEnd - 84, 124, 39);
        move(ipEdit, leftInside, cardEnd - 82, 154, 35);
        move(findButton, leftInside + 167, cardEnd - 84, 124, 39);
        move(deviceHint, leftInside, cardEnd - 35, listWidth, 32);

        move(statusTitle, rightInside, top + 20, rightInnerWidth, 22);
        move(statusHeading, rightInside, top + 48, rightInnerWidth, 28);
        move(statusMessage, rightInside, top + 84, rightInnerWidth, std::max(51, cardEnd - top - 298));
        move(cameraLabel, rightInside, cardEnd - 200, 67, 26);
        move(cameraSelect, rightInside + 68, cardEnd - 203, rightInnerWidth - 68, 140);
        move(fpsLabel, rightInside, cardEnd - 149, rightInnerWidth / 2 - 6, 22);
        move(micLabel, rightInside + rightInnerWidth / 2, cardEnd - 149, rightInnerWidth / 2, 22);
        move(fpsValue, rightInside, cardEnd - 124, rightInnerWidth / 2 - 6, 31);
        move(micValue, rightInside + rightInnerWidth / 2, cardEnd - 124, rightInnerWidth / 2, 31);
        move(streamButton, rightInside, cardEnd - 74, rightInnerWidth, 48);
        move(outputCamera, pad, cardEnd + 12, width - 320, 19);
        move(outputMic, pad, cardEnd + 33, width - 320, 19);
        move(trayHint, width - pad - 189, cardEnd + 37, 188, 23);
        move(testButton, width - pad - 124, cardEnd + 1, 124, 32);
        InvalidateRect(window, nullptr, FALSE);
    }

    const Device* selected() const {
        const int index = ListView_GetNextItem(field(deviceList), -1, LVNI_SELECTED);
        if (index < 0 || static_cast<size_t>(index) >= catalog.entries.size()) return nullptr;
        return &catalog.entries[static_cast<size_t>(index)];
    }

    void scan() {
        lastScan = GetTickCount();
        if (!state.busy) bridge.refreshDevices(adb, manualIp);
    }

    void search(bool manual) {
        wchar_t address[16]{};
        if (manual) GetWindowTextW(field(ipEdit), address, ARRAYSIZE(address));
        else SetWindowTextW(field(ipEdit), L"");
        manualIp = address;
        scan();
    }

    void setupMic() {
        const bool available = bridge.cableAvailable();
        const auto choice = MessageBoxW(window, available
            ? L"マイクは利用できます。通話アプリで「CABLE Output」を選びます。Androidのマイク権限もご確認ください。\n\nVB-Audio の VB-CABLE はドネーションウェアです。www.vb-cable.com で寄付を受け付けています。"
            : L"マイクには VB-Audio の仮想音声ドライバー VB-CABLE が必要です。カメラのみの場合は不要です。\n\nVB-CABLE はドネーションウェアです。www.vb-cable.com で寄付を受け付けています。\n\n既に導入済みの場合は CABLE Input を有効にしてください。新規の場合は「はい」で公式セットアップを開き、Install Driver を押してからPCを再起動してください。\n\nセットアップを開きますか？",
            L"マイク設定", MB_ICONINFORMATION | (available ? MB_OK : MB_YESNO | MB_DEFBUTTON2));
        if (choice != IDYES) return;
        wchar_t path[MAX_PATH]{};
        if (!GetModuleFileNameW(nullptr, path, ARRAYSIZE(path))) return;
        auto dir = std::filesystem::path(path).parent_path() / L"VB-CABLE";
        auto setup = dir / L"VBCABLE_Setup_x64.exe";
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"runas", setup.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL)) <= 32)
            MessageBoxW(window, L"セットアップを開始できませんでした。必要な場合はMSIから再インストールしてください。", appTitle, MB_OK);
    }

    void showCatalog(DeviceList next) {
        if (next.revision == catalog.revision) return;
        const Device* old = selected();
        const auto previous = old ? old->serial : L"";
        const HWND list = field(deviceList);
        rebuilding = true;
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list);
        catalog = std::move(next);
        int selection = -1;
        int firstConnected = -1;
        for (size_t i = 0; i < catalog.entries.size(); ++i) {
            const Device& device = catalog.entries[i];
            const int index = static_cast<int>(i);
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = index;
            item.pszText = const_cast<wchar_t*>(device.name.c_str());
            ListView_InsertItem(list, &item);
            const wchar_t* usb = device.usb == UsbState::connected ? (device.peer ? (device.tether ? L"USB共有" : L"Wi-Fi") : L"ADB") :
                device.usb == UsbState::unauthorized ? L"要確認" : L"未接続";
            ListView_SetItemText(list, index, 1, const_cast<wchar_t*>(usb));
            ListView_SetItemText(list, index, 2, const_cast<wchar_t*>(device.foreign ? L"別のPC" : device.paired ? L"登録済み" : L"未登録"));
            if (device.serial == previous) selection = index;
            if (firstConnected < 0 && device.usb == UsbState::connected) firstConnected = index;
        }
        if ((selection < 0 || catalog.entries[selection].usb != UsbState::connected) && !catalog.entries.empty()) selection = firstConnected >= 0 ? firstConnected : 0;
        if (selection >= 0) {
            ListView_SetItemState(list, selection, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(list, selection, FALSE);
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, TRUE);
        rebuilding = false;
    }

    void refresh() {
        if (IsWindowVisible(window)) showCatalog(bridge.devices());
        const BridgeStatus previous = state;
        state = bridge.status();
        const Device* device = selected();
        const bool online = device && device->usb == UsbState::connected &&
            (adb == (device->peer == 0)) && !device->foreign;
        for (auto id : {codeEdit, pairButton}) ShowWindow(field(id), adb ? SW_SHOWNA : SW_HIDE);
        for (auto id : {ipEdit, findButton}) ShowWindow(field(id), adb ? SW_HIDE : SW_SHOWNA);
        setText(field(modeButton), adb ? L"通常に戻る" : L"ADBに切替");
        setText(field(codeLabel), adb ? L"初回・再登録用コード" : L"自動検出できない場合はAndroidのIPを入力");
        setText(field(outputMic), bridge.cableAvailable() ? L"マイク  CABLE Output" : L"映像のみ利用可能 ・ 音声を使うには「マイク設定」を開きます");
        for (auto id : {modeButton, ipEdit, findButton, refreshButton, audioSetup}) EnableWindow(field(id), !state.busy);
        const bool available = online && !state.busy;
        updateCameraChoices(device);
        setText(field(qualityText), qualitySummary(quality));
        setText(field(statusHeading), state.streaming ? L"配信中" : state.busy ? L"処理中" : L"待機中");
        setText(field(statusMessage), state.message);
        setText(field(fpsValue), std::to_wstring(state.fps) + L" fps");
        setText(field(micValue), std::to_wstring(state.level) + L" %");
        setText(field(streamButton), state.busy ? L"停止" : online && !adb && !device->paired ? L"登録して開始" : L"配信を開始");
        EnableWindow(field(deviceList), !state.busy);
        EnableWindow(field(streamButton), state.busy || (available && (!adb || device->paired)));
        EnableWindow(field(codeEdit), available);
        EnableWindow(field(pairButton), available);
        EnableWindow(field(testButton), !state.busy);
        EnableWindow(field(qualityButton), !state.busy);
        EnableWindow(field(cameraSelect), !state.busy || (state.streaming && state.switching == Lens::phone));
        if (previous.streaming != state.streaming || previous.busy != state.busy) {
            InvalidateRect(field(statusHeading), nullptr, TRUE);
            InvalidateRect(field(streamButton), nullptr, FALSE);
        }
        if (!catalog.notice.empty()) setText(field(deviceHint), catalog.notice);
        else if (!device) setText(field(deviceHint), L"Androidアプリで接続方法を選び、配信を開始します。");
        else if (device->foreign) setText(field(deviceHint), L"別のPCに登録済みです。Androidで登録を解除してください。");
        else if (!adb && online && !device->paired) setText(field(deviceHint), L"「登録して開始」を押し、両画面の番号を照合します。");
        else if (device->usb == UsbState::unauthorized) setText(field(deviceHint), L"AndroidのUSBデバッグ確認画面でこのPCを許可します。");
        else if (!online) setText(field(deviceHint), L"Androidで配信またはPCからの開始を許可します。");
        else if (device->paired) setText(field(deviceHint), L"登録済みの端末はコード入力なしで配信できます。");
        else setText(field(deviceHint), L"Androidで「配信を開始」を押し、表示された8桁を入力します。");
        updateTray();
    }

    void updateCameraChoices(const Device* device) {
        static constexpr std::array names{L"Android側の選択", L"前面", L"背面（標準）",
                                        L"背面（広角）", L"背面（超広角）", L"背面（望遠）"};
        const uint8_t mask = state.streaming ? state.cameraMask :
            static_cast<uint8_t>((device ? bridge.cameraChoices(*device, quality) : basicLenses) | lensBit(Lens::phone));
        const HWND control = field(cameraSelect);
        if (shownCameras != mask) {
            shownCameras = mask;
            SendMessageW(control, CB_RESETCONTENT, 0, 0);
            for (size_t code = 0; code < names.size(); ++code) {
                if (!(mask & lensBit(static_cast<Lens>(code)))) continue;
                const auto index = SendMessageW(control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(names[code]));
                if (index >= 0) SendMessageW(control, CB_SETITEMDATA, index, static_cast<LPARAM>(code));
            }
        }
        if (!state.streaming && !(mask & lensBit(initialCamera))) initialCamera = Lens::phone;
        const auto lens = state.streaming ? (state.switching == Lens::phone ? state.camera : state.switching) : initialCamera;
        const auto selectedIndex = SendMessageW(control, CB_GETCURSEL, 0, 0);
        if (selectedIndex >= 0 && SendMessageW(control, CB_GETITEMDATA, selectedIndex, 0) == static_cast<LPARAM>(lens)) return;
        const auto count = SendMessageW(control, CB_GETCOUNT, 0, 0);
        for (LRESULT index = 0; index < count; ++index) {
            if (SendMessageW(control, CB_GETITEMDATA, index, 0) == static_cast<LPARAM>(lens)) {
                SendMessageW(control, CB_SETCURSEL, index, 0);
                return;
            }
        }
    }

    void cameraChanged() {
        const HWND control = field(cameraSelect);
        const auto index = SendMessageW(control, CB_GETCURSEL, 0, 0);
        if (index == CB_ERR) return;
        const auto data = SendMessageW(control, CB_GETITEMDATA, index, 0);
        if (data == CB_ERR) return;
        const auto selected = static_cast<Lens>(data);
        if (state.streaming) bridge.selectCamera(selected);
        else if (!state.busy) initialCamera = selected;
        refresh();
    }

    void connect(bool pair) {
        if (!pair && state.busy) {
            bridge.disconnect();
            return;
        }
        const Device* device = selected();
        if (!device || device->usb != UsbState::connected) return;
        if (!pair) bridge.connect(*device, quality, initialCamera);
        else {
            std::array<wchar_t, 9> code{};
            if (GetWindowTextW(field(codeEdit), code.data(), static_cast<int>(code.size())) != 8 ||
                !std::all_of(code.begin(), code.begin() + 8, [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; })) {
                MessageBoxW(window, L"Androidに表示された8桁の接続コードを入力します。再登録する場合は、先にAndroidでPC登録を解除してください。",
                    appTitle, MB_OK | MB_ICONINFORMATION);
                SetFocus(field(codeEdit));
                return;
            }
            bridge.connect(*device, quality, initialCamera, code.data());
            SetWindowTextW(field(codeEdit), L"");
        }
        refresh();
    }

    NOTIFYICONDATAW trayData() const {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window;
        data.uID = 1;
        return data;
    }

    void addTray() {
        auto data = trayData();
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        data.uCallbackMessage = trayMessage;
        data.hIcon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(data.szTip, appTitle);
        tray = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
        if (!tray) return;
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
        trayState = -1;
    }

    void updateTray() {
        const int next = state.streaming ? 2 : state.busy ? 1 : 0;
        if (tray && next != trayState) {
            auto data = trayData();
            data.uFlags = NIF_TIP | NIF_SHOWTIP;
            swprintf_s(data.szTip, L"%s — %s", appTitle, next == 2 ? L"配信中" : next == 1 ? L"処理中" : L"待機中");
            if (Shell_NotifyIconW(NIM_MODIFY, &data)) trayState = next;
        }
    }

    void show() {
        ShowWindow(window, SW_RESTORE);
        SetForegroundWindow(window);
        scan();
        refresh();
    }

    void hide() {
        if (!tray) addTray();
        ShowWindow(window, tray ? SW_HIDE : SW_MINIMIZE);
    }

    void popup(POINT point) {
        const HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, trayOpen, L"ウィンドウを開く");
        AppendMenuW(menu, MF_STRING | (state.busy ? 0 : MF_GRAYED), trayStop, L"配信を停止");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, trayExit, L"アプリを終了");
        SetForegroundWindow(window);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, window, nullptr);
        PostMessageW(window, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    LRESULT colorLabel(WPARAM dc, LPARAM control) const {
        const HDC hdc = reinterpret_cast<HDC>(dc);
        const auto id = static_cast<Field>(GetDlgCtrlID(reinterpret_cast<HWND>(control)));
        SetBkMode(hdc, TRANSPARENT);
        if (id >= statusTitle && id <= micValue) {
            COLORREF color = theme.consoleText;
            if (id == statusHeading) color = state.streaming ? theme.consoleAccent : theme.consoleText;
            SetTextColor(hdc, color);
            return reinterpret_cast<LRESULT>(brushes[2]);
        }
        SetTextColor(hdc, id == heading || id == listTitle ? theme.ink : theme.muted);
        return reinterpret_cast<LRESULT>(brushes[id >= listTitle && id <= deviceHint ? 1 : 0]);
    }

    void drawButton(const DRAWITEMSTRUCT& item) const {
        const auto id = static_cast<Field>(item.CtlID);
        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        const bool isPrimary = id == streamButton;
        const COLORREF background = isPrimary ? theme.console :
            (id == testButton || id == qualityButton || id == audioSetup ? theme.canvas : theme.surface);
        COLORREF fill = isPrimary ? (state.busy ? theme.red : theme.blue) : theme.surface;
        if (disabled) fill = isPrimary ? theme.console : theme.canvas;
        if (!disabled && (item.itemState & ODS_SELECTED)) fill = theme.ink;
        const COLORREF border = isPrimary && !disabled ? fill : theme.border;
        const COLORREF textColor = isPrimary && disabled ? theme.consoleText :
            (isPrimary || (item.itemState & ODS_SELECTED)) ? theme.white : theme.ink;
        const HBRUSH outer = CreateSolidBrush(background);
        FillRect(item.hDC, &item.rcItem, outer);
        DeleteObject(outer);
        solidRounded(item.hDC, item.rcItem, fill, border, dp(15));
        wchar_t caption[64]{};
        GetWindowTextW(item.hwndItem, caption, ARRAYSIZE(caption));
        auto box = item.rcItem;
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, textColor);
        const auto old = SelectObject(item.hDC, fonts[0]);
        DrawTextW(item.hDC, caption, -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(item.hDC, old);
        if (item.itemState & ODS_FOCUS) {
            InflateRect(&box, -dp(4), -dp(4));
            DrawFocusRect(item.hDC, &box);
        }
    }

    void paint() const {
        PAINTSTRUCT frame{};
        const HDC dc = BeginPaint(window, &frame);
        FillRect(dc, &frame.rcPaint, brushes[0]);
        solidRounded(dc, leftCard, theme.surface, theme.border, dp(36));
        solidRounded(dc, rightCard, theme.console, theme.console, dp(36));
        if (icon) DrawIconEx(dc, dp(26), dp(25), icon, dp(42), dp(42), 0, nullptr, DI_NORMAL);
        EndPaint(window, &frame);
    }
};

LRESULT CALLBACK windowProc(HWND window, UINT command, WPARAM wParam, LPARAM lParam) {
    if (command == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* app = static_cast<App*>(create->lpCreateParams);
        app->window = window;
        app->dpi = GetDpiForWindow(window);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    const auto app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!app) return DefWindowProcW(window, command, wParam, lParam);
    if (command == app->taskbarCreated) {
        app->addTray();
        app->updateTray();
        if (!app->tray && !IsWindowVisible(window)) app->show();
        return 0;
    }
    switch (command) {
    case WM_CREATE: return app->create() ? 0 : -1;
    case WM_SIZE:
        if (app->field(deviceList) && wParam != SIZE_MINIMIZED) app->layout();
        return 0;
    case WM_DPICHANGED: {
        app->dpi = HIWORD(wParam);
        app->makeFonts();
        const auto box = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(window, nullptr, box->left, box->top, box->right - box->left, box->bottom - box->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        app->layout();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const auto limits = reinterpret_cast<MINMAXINFO*>(lParam);
        limits->ptMinTrackSize = {app->dp(820), app->dp(560)};
        return 0;
    }
    case WM_PAINT: app->paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CTLCOLORSTATIC: return app->colorLabel(wParam, lParam);
    case WM_DRAWITEM:
        app->drawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
        return TRUE;
    case WM_NOTIFY: {
        const auto notice = reinterpret_cast<const NMHDR*>(lParam);
        if (notice->idFrom == deviceList && notice->code == LVN_ITEMCHANGED && !app->rebuilding) app->refresh();
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case streamButton: app->connect(false); return 0;
        case pairButton: app->connect(true); return 0;
        case refreshButton: app->search(false); return 0;
        case findButton: app->search(true); return 0;
        case audioSetup: app->setupMic(); return 0;
        case modeButton:
            app->adb = !app->adb;
            app->search(false);
            app->refresh();
            return 0;
        case qualityButton:
            if (!app->state.busy) showQualityDialog(window, app->quality);
            app->refresh();
            return 0;
        case cameraSelect:
            if (HIWORD(wParam) == CBN_SELCHANGE) app->cameraChanged();
            return 0;
        case testButton: app->bridge.test(); app->refresh(); return 0;
        case trayOpen: app->show(); return 0;
        case trayStop: app->bridge.disconnect(); return 0;
        case trayExit: DestroyWindow(window); return 0;
        }
        break;
    case WM_TIMER:
        if (IsWindowVisible(window) && GetTickCount() - app->lastScan >= 2400) app->scan();
        app->refresh();
        return 0;
    case reopenMessage:
        app->show();
        return 0;
    case trayMessage: {
        const UINT event = LOWORD(lParam);
        if (event == NIN_SELECT || event == NIN_KEYSELECT || event == WM_LBUTTONDBLCLK) app->show();
        if (event == WM_CONTEXTMENU || event == WM_RBUTTONUP) {
            POINT point{};
            GetCursorPos(&point);
            app->popup(point);
        }
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_MINIMIZE && app->tray) { app->hide(); return 0; }
        break;
    case WM_CLOSE:
        app->hide();
        return 0;
    case WM_DESTROY: {
        KillTimer(window, timerId);
        if (app->tray) {
            auto data = app->trayData();
            Shell_NotifyIconW(NIM_DELETE, &data);
        }
        app->bridge.disconnect();
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(window, command, wParam, lParam);
}

int runApp(HINSTANCE instance, int show) {
    // Camera Frame Server loads the source through the machine-level COM registration.
    ComPtr<IClassFactory> factory;
    HRESULT result = CoGetClassObject(cameraClsid, CLSCTX_INPROC_SERVER, nullptr, IID_PPV_ARGS(&factory));
    if (FAILED(result)) {
        MessageBoxW(nullptr, L"仮想カメラを登録できませんでした。MSIを使って修復してください。",
            appTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    factory.Reset();
    App app;
    ComPtr<IMFVirtualCamera> camera;
    result = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
        MFVirtualCameraAccess_CurrentUser, L"Android USB Camera", cameraClsidText, nullptr, 0, &camera);
    if (SUCCEEDED(result)) result = camera->Start(nullptr);
    if (FAILED(result)) {
        wchar_t failure[180]{};
        swprintf_s(failure, L"仮想カメラを開始できません (0x%08lX)。Windowsのカメラのプライバシー設定とインストールを確認してください。",
            static_cast<unsigned long>(result));
        MessageBoxW(nullptr, failure, appTitle, MB_OK | MB_ICONERROR);
        return 1;
    }

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = className;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = app.icon ? app.icon : LoadIconW(nullptr, IDI_APPLICATION);
    if (!RegisterClassW(&windowClass)) return 1;

    constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    const UINT dpi = GetDpiForSystem();
    RECT area{0, 0, MulDiv(960, dpi, 96), MulDiv(555, dpi, 96)};
    AdjustWindowRectExForDpi(&area, style, FALSE, 0, dpi);
    const HWND window = CreateWindowExW(0, className, appTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
        area.right - area.left, area.bottom - area.top, nullptr, nullptr, instance, &app);
    if (!window) return 1;
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    ShowWindow(window, show == SW_HIDE ? SW_SHOWNORMAL : show);
    app.refresh();

    MSG message{};
    BOOL next;
    while ((next = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (!IsWindowVisible(window) || !IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    camera->Shutdown();
    return next == -1 ? 1 : static_cast<int>(message.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HANDLE unique = CreateMutexW(nullptr, TRUE, LR"(Local\AndroidUsbCameraReceiver.531A4D80)");
    if (!unique) return 1;
    struct CloseMutex { HANDLE value; ~CloseMutex() { CloseHandle(value); } } guard{unique};
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        for (int i = 0; i < 25; ++i) {
            if (const HWND existing = FindWindowW(className, nullptr)) {
                PostMessageW(existing, reopenMessage, 0, 0);
                return 0;
            }
            Sleep(80);
        }
        return 1;
    }
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(result)) return 1;
    result = MFStartup(MF_VERSION);
    if (FAILED(result)) {
        CoUninitialize();
        MessageBoxW(nullptr, L"Windows Media Foundationを起動できません。Windows 11 Nではメディア機能パックの導入を確認してください。",
            appTitle, MB_OK | MB_ICONERROR);
        return 1;
    }

    WSADATA sockets{};
    const int socketError = WSAStartup(MAKEWORD(2, 2), &sockets);
    int exitCode = 1;
    if (socketError == 0) {
        try {
            exitCode = runApp(instance, show);
        } catch (...) {
            MessageBoxW(nullptr, L"受信アプリを開始できません。すでに起動している場合は、そのウィンドウを使ってください。",
                appTitle, MB_OK | MB_ICONERROR);
        }
        WSACleanup();
    } else {
        MessageBoxW(nullptr, L"Windowsのローカル通信を初期化できません。", appTitle, MB_OK | MB_ICONERROR);
    }
    MFShutdown();
    CoUninitialize();
    return exitCode;
}
