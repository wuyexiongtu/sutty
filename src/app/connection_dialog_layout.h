#pragma once

#include <windows.h>

namespace sutty::connection_dialog_internal {

// Keeps a top-level dialog window inside the usable monitor area. When the
// requested window is taller than the work area, its height is reduced to the
// available height so the title and close path remain reachable instead of
// being pushed off-screen.
inline RECT ClampDialogRectToWorkArea(const RECT& desired,
                                      const RECT& work_area) {
    const int work_width = work_area.right - work_area.left;
    const int work_height = work_area.bottom - work_area.top;
    if (work_width <= 0 || work_height <= 0) {
        return desired;
    }

    int width = desired.right - desired.left;
    int height = desired.bottom - desired.top;
    if (width <= 0 || height <= 0) {
        return desired;
    }
    if (width > work_width) {
        width = work_width;
    }
    if (height > work_height) {
        height = work_height;
    }

    int left = desired.left;
    if (left < work_area.left) {
        left = work_area.left;
    }
    if (left + width > work_area.right) {
        left = work_area.right - width;
    }

    int top = desired.top;
    if (top < work_area.top) {
        top = work_area.top;
    }
    if (top + height > work_area.bottom) {
        top = work_area.bottom - height;
    }

    RECT clamped = {left, top, left + width, top + height};
    return clamped;
}

}  // namespace sutty::connection_dialog_internal
