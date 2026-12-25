// SUT-19 window-level recovery test: parks AppWindow's renderer in
// kUnavailable, proves WM_PAINT does not retry on its own, then proves
// WM_DISPLAYCHANGE revives it while an unchanged-DPI WM_SETTINGCHANGE does not.

#include "app_window.h"

#include <windows.h>

#include <cstdio>

namespace {

void InvalidateAndUpdate(HWND hwnd) {
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

bool PaintUntilUnavailable(sutty::AppWindow& window, int* frames) {
    *frames = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        InvalidateAndUpdate(window.hwnd());
        ++*frames;
        if (window.renderer_state() == sutty::render::RendererState::kUnavailable) {
            return true;
        }
    }
    return false;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    // Use the real system metrics so an unchanged-DPI WM_SETTINGCHANGE really is
    // unchanged; a fixed 96/168 value would make RefreshDpi report a change.
    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics::QuerySystem(), true);
    if (!window.Create(SW_HIDE)) {
        std::printf("d2d_recovery create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    RECT outer{0, 0, 960, 640};
    AdjustWindowRectEx(&outer, WS_OVERLAPPEDWINDOW, TRUE, 0);
    SetWindowPos(
        hwnd,
        nullptr,
        100,
        100,
        outer.right - outer.left,
        outer.bottom - outer.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndUpdate(hwnd);
    InvalidateAndUpdate(hwnd);

    const bool ready_initially = window.d2d_ready();

    window.renderer_for_testing().SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);
    int frames_to_unavailable = 0;
    const bool became_unavailable = PaintUntilUnavailable(window, &frames_to_unavailable);
    const bool unavailable_last_hr = window.renderer_for_testing().last_hr() ==
                                     D2DERR_RECREATE_TARGET;

    // WM_PAINT must not revive the renderer by itself.
    InvalidateAndUpdate(hwnd);
    const bool stayed_unavailable = window.renderer_state() ==
                                    sutty::render::RendererState::kUnavailable;

    // Explicit display event recovery.
    window.renderer_for_testing().SetEndDrawResultForTesting(S_OK);
    SendMessageW(hwnd, WM_DISPLAYCHANGE, 0, 0);
    const bool recovered = window.d2d_ready();
    RECT update{};
    const bool full_invalidated = GetUpdateRect(hwnd, &update, FALSE) != FALSE;
    InvalidateAndUpdate(hwnd);
    const bool repainted_clean = GetUpdateRect(hwnd, &update, FALSE) == FALSE;

    // An unchanged-DPI WM_SETTINGCHANGE must not attempt recovery.
    window.renderer_for_testing().SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);
    int frames_second = 0;
    const bool unavailable_again = PaintUntilUnavailable(window, &frames_second);
    window.renderer_for_testing().SetEndDrawResultForTesting(S_OK);
    SendMessageW(hwnd, WM_SETTINGCHANGE, 0, 0);
    const bool settingchange_kept_unavailable =
        window.renderer_state() == sutty::render::RendererState::kUnavailable;

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = ready_initially && became_unavailable && unavailable_last_hr &&
                      stayed_unavailable && recovered && full_invalidated &&
                      repainted_clean && unavailable_again && settingchange_kept_unavailable &&
                      closed;

    std::printf(
        "d2d_recovery ready=%d unavailable=%d frames=%d last_hr=%s paint_no_retry=%d "
        "recovered=%d invalidated=%d repaint=%d unavailable2=%d settingchange=%d close=%d exit=%d\n",
        ready_initially ? 1 : 0,
        became_unavailable ? 1 : 0,
        frames_to_unavailable,
        unavailable_last_hr ? "recreate" : "other",
        stayed_unavailable ? 1 : 0,
        recovered ? 1 : 0,
        full_invalidated ? 1 : 0,
        repainted_clean ? 1 : 0,
        unavailable_again ? 1 : 0,
        settingchange_kept_unavailable ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
