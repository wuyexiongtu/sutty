// P2-4: a persistent text-build allocation failure must not spin inside
// WM_PAINT. The first failure retries immediately; later failures move to a
// bounded timer backoff, and a successful paint resets the retry state.
#include "app_window.h"

#include "text_run.h"

#include <windows.h>

#include <cstdio>

namespace {

bool HasPendingPaint(HWND hwnd) {
    return GetUpdateRect(hwnd, nullptr, FALSE) != FALSE;
}

void InvalidateAndUpdate(HWND hwnd) {
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

void PumpMessagesFor(HWND hwnd, DWORD milliseconds) {
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < milliseconds) {
        MSG message{};
        while (PeekMessageW(&message, hwnd, 0, 0, PM_REMOVE) != FALSE) {
            if (message.message == WM_QUIT) {
                return;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (IsWindow(hwnd) == FALSE) {
            return;
        }
        Sleep(1);
    }
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, true);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_paint_retry create=failed exit=1\n");
        return 1;
    }

    HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    SetWindowPos(
        hwnd,
        nullptr,
        100,
        100,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndUpdate(hwnd);
    InvalidateAndUpdate(hwnd);
    window.set_cursor_visible_for_testing(false);

    const bool ready = window.d2d_ready() && window.grid_valid();

    // Persistent body-build failure. The first paint should still leave one
    // immediate retry; the second paint must arm the backoff timer instead of
    // invalidating in a tight loop.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    sutty::render::TextRunBuilder::FailBuildsForTesting(64);
    InvalidateAndUpdate(hwnd);

    const bool first_alive = IsWindow(hwnd) != FALSE;
    const bool first_pending = HasPendingPaint(hwnd);
    const unsigned first_builds =
        sutty::render::TextRunBuilder::BuildCallCountForTesting();

    for (int i = 0; i < 24; ++i) {
        UpdateWindow(hwnd);
    }
    const unsigned builds_after_spin =
        sutty::render::TextRunBuilder::BuildCallCountForTesting();
    const bool timer_engaged = window.paint_retry_timer_active_for_testing();
    const bool backoff_pending = !HasPendingPaint(hwnd);
    const unsigned delay_after_spin =
        window.paint_retry_delay_for_testing();
    const bool delay_positive = delay_after_spin >= 50;
    const bool bounded_spin = builds_after_spin <= 3;

    PumpMessagesFor(hwnd, 180);
    UpdateWindow(hwnd);
    const unsigned builds_after_timer =
        sutty::render::TextRunBuilder::BuildCallCountForTesting();
    const bool timer_attempted = builds_after_timer > builds_after_spin;
    const bool timer_active_after_timer =
        window.paint_retry_timer_active_for_testing();
    const unsigned delay_after_timer =
        window.paint_retry_delay_for_testing();
    const bool delay_grew = delay_after_timer >= 100;

    // Clear the injected failure. One successful paint must recover the body,
    // cancel the timer, and reset the failure count.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    InvalidateAndUpdate(hwnd);
    const bool recovered =
        !HasPendingPaint(hwnd) &&
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 1 &&
        !window.paint_retry_timer_active_for_testing() &&
        window.paint_retry_count_for_testing() == 0 &&
        window.paint_retry_delay_for_testing() == 0;

    // Arm the timer again, then close the window; WM_DESTROY must clean it up.
    sutty::render::TextRunBuilder::FailBuildsForTesting(4);
    InvalidateAndUpdate(hwnd);
    UpdateWindow(hwnd);
    const bool timer_before_close =
        window.paint_retry_timer_active_for_testing();

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;
    const bool timer_cleared_on_close =
        !window.paint_retry_timer_active_for_testing();

    const bool pass =
        ready && first_alive && first_pending && first_builds == 1 &&
        timer_engaged && backoff_pending && delay_positive && bounded_spin &&
        timer_attempted && timer_active_after_timer && delay_grew && recovered &&
        timer_before_close && closed && timer_cleared_on_close;

    std::printf(
        "window_paint_retry ready=%d first_alive=%d first_pending=%d "
        "first_builds=%u spin_builds=%u timer=%d backoff_pending=%d "
        "delay=%u timer_builds=%u timer_after=%d delay_after=%u "
        "recovered=%d timer_close=%d close=%d exit=%d\n",
        ready ? 1 : 0,
        first_alive ? 1 : 0,
        first_pending ? 1 : 0,
        first_builds,
        builds_after_spin,
        timer_engaged ? 1 : 0,
        backoff_pending ? 1 : 0,
        delay_after_spin,
        builds_after_timer,
        timer_active_after_timer ? 1 : 0,
        delay_after_timer,
        recovered ? 1 : 0,
        timer_before_close ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);
    return pass ? 0 : 1;
}
