#pragma once

#include <windows.h>

namespace sutty::win32 {

// Win7 exposes only system DPI. Read it once from the screen DC; do not use
// Win8+ APIs such as GetDpiForWindow or GetSystemMetricsForDpi.
struct DpiMetrics {
    int dpi_x = 96;
    int dpi_y = 96;

    static DpiMetrics QuerySystem() noexcept;

    int ScaleDip(int dip) const noexcept;
    int ScaleDipX(int dip) const noexcept;
    int ScaleDipY(int dip) const noexcept;
};

}  // namespace sutty::win32
