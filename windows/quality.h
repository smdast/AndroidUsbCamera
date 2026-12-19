#pragma once

#include <windows.h>
#include "receiver.h"

namespace usb_camera {

StreamOptions loadQuality();
void showQualityDialog(HWND owner, StreamOptions& options);
std::wstring qualitySummary(const StreamOptions& options);

} // namespace usb_camera
