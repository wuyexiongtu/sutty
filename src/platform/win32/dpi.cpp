#include "dpi.h"

namespace sutty::win32 {

DpiMetrics DpiMetrics::QuerySystem() noexcept {
    DpiMetrics metrics;

    HDC screen = GetDC(nullptr);
    if (screen != nullptr) {
        const int dpi_x = GetDeviceCaps(screen, LOGPIXELSX);
        const int dpi_y = GetDeviceCaps(screen, LOGPIXELSY);
        ReleaseDC(nullptr, screen);

        if (dpi_x > 0) {
            metrics.dpi_x = dpi_x;
        }
        if (dpi_y > 0) {
            metrics.dpi_y = dpi_y;
        }
    }

    return metrics;
}

int DpiMetrics::ScaleDip(int dip) const noexcept {
    return ScaleDipX(dip);
}

int DpiMetrics::ScaleDipX(int dip) const noexcept {
    if (dip <= 0 || dpi_x <= 0) {
        return 0;
    }
    const int scaled = MulDiv(dip, dpi_x, 96);
    // AUD-69: MulDiv returns -1 on overflow; fall back to the unscaled DIP so
    // layout never sees a negative pixel size.
    return scaled < 0 ? dip : scaled;
}

int DpiMetrics::ScaleDipY(int dip) const noexcept {
    if (dip <= 0 || dpi_y <= 0) {
        return 0;
    }
    const int scaled = MulDiv(dip, dpi_y, 96);
    return scaled < 0 ? dip : scaled;
}

}  // namespace sutty::win32
