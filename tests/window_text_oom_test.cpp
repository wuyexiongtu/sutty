// prove WM_PAINT contains text/cursor allocation failures, always
// closes the D2D frame, and repaints the body on the next frame.
#include "app_window.h"
#include "test_text_fixture.h"

#include "text_run.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace {

constexpr int kMinimumBaselinePixels = 40;
constexpr int kMinimumRecoveredPixels = 40;

struct Capture {
    HBITMAP bitmap = nullptr;
    HDC memory_dc = nullptr;
    HDC window_dc = nullptr;
    HGDIOBJ previous_bitmap = nullptr;
    const std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;
};

void ReleaseCapture(Capture& capture) {
    if (capture.memory_dc != nullptr) {
        if (capture.previous_bitmap != nullptr) {
            SelectObject(capture.memory_dc, capture.previous_bitmap);
        }
        DeleteDC(capture.memory_dc);
    }
    if (capture.bitmap != nullptr) {
        DeleteObject(capture.bitmap);
    }
    if (capture.window_dc != nullptr) {
        ReleaseDC(nullptr, capture.window_dc);
    }
    capture = Capture{};
}

bool CaptureClient(HWND hwnd, Capture& capture) {
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return false;
    }
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    capture.bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (capture.bitmap == nullptr || bits == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.window_dc = GetDC(hwnd);
    if (capture.window_dc == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.memory_dc = CreateCompatibleDC(capture.window_dc);
    if (capture.memory_dc == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    capture.previous_bitmap = SelectObject(capture.memory_dc, capture.bitmap);
    if (capture.previous_bitmap == nullptr) {
        ReleaseCapture(capture);
        return false;
    }

    if (BitBlt(
            capture.memory_dc,
            0,
            0,
            width,
            height,
            capture.window_dc,
            0,
            0,
            SRCCOPY) == FALSE) {
        ReleaseCapture(capture);
        return false;
    }

    capture.pixels = static_cast<const std::uint32_t*>(bits);
    capture.width = width;
    capture.height = height;
    return true;
}

int BrightPixels(const Capture& capture, const RECT& area) {
    if (capture.pixels == nullptr || capture.width <= 0 || capture.height <= 0) {
        return -1;
    }

    const int left = area.left < 0 ? 0 : static_cast<int>(area.left);
    const int top = area.top < 0 ? 0 : static_cast<int>(area.top);
    const int right =
        area.right > capture.width ? capture.width : static_cast<int>(area.right);
    const int bottom =
        area.bottom > capture.height ? capture.height : static_cast<int>(area.bottom);
    if (right <= left || bottom <= top) {
        return -1;
    }

    int bright = 0;
    for (int y = top; y < bottom; ++y) {
        const std::uint32_t* row = capture.pixels + static_cast<std::size_t>(y) * capture.width;
        for (int x = left; x < right; ++x) {
            const std::uint32_t pixel = row[x];
            const unsigned red = (pixel >> 16) & 0xFF;
            const unsigned green = (pixel >> 8) & 0xFF;
            const unsigned blue = pixel & 0xFF;
            if (red + green + blue > 300) {
                ++bright;
            }
        }
    }
    return bright;
}

void InvalidateAndUpdate(HWND hwnd) {
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
}

bool HasPendingPaint(HWND hwnd) {
    return GetUpdateRect(hwnd, nullptr, FALSE) != FALSE;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, true);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_text_oom create=failed exit=1\n");
        return 1;
    }

    const HWND hwnd = window.hwnd();
    RECT window_rect{0, 0, 960, 640};
    AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, TRUE, 0);
    // Keep the whole client area on-screen; a smaller hosted desktop clips
    // the right/bottom edges and leaves them unpainted in captures.
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    InvalidateAndUpdate(hwnd);
    InvalidateAndUpdate(hwnd);
    const bool fixture_ok = sutty::test::InjectTextFixture(window);

    window.set_cursor_visible_for_testing(false);
    const bool cursor_cell_set = window.SetCursorCell(1, 1);
    const auto& initial_snapshot = window.text_snapshot_for_testing();
    const bool cursor_cell_nonempty =
        window.cursor_row() < initial_snapshot.rows.size() &&
        window.cursor_column() <
            initial_snapshot.rows[window.cursor_row()].cells.size() &&
        !initial_snapshot.rows[window.cursor_row()]
             .cells[window.cursor_column()]
             .cluster.empty();
    InvalidateAndUpdate(hwnd);
    UpdateWindow(hwnd);
    const bool no_pending_before_body = !HasPendingPaint(hwnd);

    const bool ready_before = window.d2d_ready() && window.grid_valid();
    Capture baseline{};
    const bool baseline_captured = CaptureClient(hwnd, baseline);
    const int baseline_bright =
        baseline_captured ? BrightPixels(baseline, window.layout().canvas) : -1;
    ReleaseCapture(baseline);

    // bad_alloc in the body build: WM_PAINT must survive, close the frame,
    // leave the body blank until the next paint, and schedule that next paint.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    sutty::render::TextRunBuilder::FailNextBuildForTesting();
    InvalidateAndUpdate(hwnd);

    const bool alive_after_oom = IsWindow(hwnd) != FALSE;
    const bool frame_closed_after_oom =
        !window.renderer_for_testing().in_frame_for_testing();
    const bool renderer_ready_after_oom = window.d2d_ready();
    const bool body_retry_pending = HasPendingPaint(hwnd);
    Capture failed{};
    const bool failed_captured = CaptureClient(hwnd, failed);
    const int failed_bright =
        failed_captured ? BrightPixels(failed, window.layout().canvas) : -1;
    ReleaseCapture(failed);

    UpdateWindow(hwnd);
    const bool body_retry_drained =
        !HasPendingPaint(hwnd) &&
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 2;
    Capture recovered{};
    const bool recovered_captured = CaptureClient(hwnd, recovered);
    const int recovered_bright =
        recovered_captured ? BrightPixels(recovered, window.layout().canvas) : -1;
    ReleaseCapture(recovered);

    // length_error must be contained by the same boundary.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    sutty::render::TextRunBuilder::FailNextBuildForTesting(true);
    InvalidateAndUpdate(hwnd);
    const bool alive_after_length = IsWindow(hwnd) != FALSE;
    const bool frame_closed_after_length =
        !window.renderer_for_testing().in_frame_for_testing();
    const bool length_retry_pending = HasPendingPaint(hwnd);
    UpdateWindow(hwnd);
    const bool length_retry_drained =
        !HasPendingPaint(hwnd) &&
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 2;
    Capture recovered_length{};
    const bool recovered_length_captured = CaptureClient(hwnd, recovered_length);
    const int recovered_length_bright =
        recovered_length_captured
            ? BrightPixels(recovered_length, window.layout().canvas)
            : -1;
    ReleaseCapture(recovered_length);

    // Cursor rebuild is a separate allocation site. Fail only the second Build
    // in the frame so the body succeeds and BuildD2DCursorText() is reached.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    window.set_cursor_visible_for_testing(true);
    sutty::render::TextRunBuilder::FailBuildNumberForTesting(2);
    InvalidateAndUpdate(hwnd);
    const bool alive_after_cursor_oom = IsWindow(hwnd) != FALSE;
    const bool frame_closed_after_cursor_oom =
        !window.renderer_for_testing().in_frame_for_testing();
    const bool cursor_retry_pending = HasPendingPaint(hwnd);
    const bool cursor_build_attempted =
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 2;
    UpdateWindow(hwnd);
    const bool cursor_repainted =
        !HasPendingPaint(hwnd) &&
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 4 &&
        window.d2d_ready() && window.cursor_visible();

    // Two queued one-shot failures must fail both the body and cursor builds
    // in one frame, then recover on the next paint.
    sutty::render::TextRunBuilder::ResetBuildTrackingForTesting();
    sutty::render::TextRunBuilder::FailNextBuildForTesting();
    sutty::render::TextRunBuilder::FailNextBuildForTesting();
    InvalidateAndUpdate(hwnd);
    const bool queue_alive = IsWindow(hwnd) != FALSE;
    const bool queue_frame_closed =
        !window.renderer_for_testing().in_frame_for_testing();
    const bool queue_retry_pending = HasPendingPaint(hwnd);
    const bool queue_builds_attempted =
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 2;
    UpdateWindow(hwnd);
    const bool queue_drained =
        !HasPendingPaint(hwnd) &&
        sutty::render::TextRunBuilder::BuildCallCountForTesting() == 4;

    const std::wstring status_after_recovery = window.status_text_for_testing();
    const bool status_ready = status_after_recovery.empty();

    // search-strip construction failure must degrade to a literal label
    // without unwinding, and the next paint must rebuild the real label.
    window.OpenSearchForTesting(L"needle");
    const RECT search_bar = window.layout().search_bar;
    const bool search_bar_valid =
        search_bar.right > search_bar.left && search_bar.bottom > search_bar.top;
    window.FailNextSearchTextBuildForTesting();
    InvalidateAndUpdate(hwnd);
    const bool search_alive = IsWindow(hwnd) != FALSE;
    const bool search_frame_closed =
        !window.renderer_for_testing().in_frame_for_testing();
    Capture search_failed{};
    const bool search_failed_captured = CaptureClient(hwnd, search_failed);
    const int search_failed_bright =
        search_failed_captured ? BrightPixels(search_failed, search_bar) : -1;
    ReleaseCapture(search_failed);
    InvalidateAndUpdate(hwnd);
    Capture search_recovered{};
    const bool search_recovered_captured = CaptureClient(hwnd, search_recovered);
    const int search_recovered_bright =
        search_recovered_captured ? BrightPixels(search_recovered, search_bar) : -1;
    ReleaseCapture(search_recovered);
    const bool search_visible = window.search_visible_for_testing();

    // BuildStartFailureText allocation failure must skip the modal but
    // keep the window and the one-shot prompt state intact.
    sutty::session::SessionStatus start_failure;
    start_failure.end_reason = sutty::session::SessionEndReason::kStartFailed;
    sutty::session::FailNextStartFailureTextForTesting();
    window.PromptStartFailureForTesting(start_failure);
    const bool prompt_alive = IsWindow(hwnd) != FALSE;
    const bool prompt_consumed = window.start_failure_prompted_for_testing();

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass =
        fixture_ok && ready_before && cursor_cell_set && cursor_cell_nonempty &&
        no_pending_before_body && baseline_captured &&
        baseline_bright >= kMinimumBaselinePixels &&
        alive_after_oom && frame_closed_after_oom &&
        renderer_ready_after_oom && body_retry_pending && body_retry_drained &&
        failed_captured && failed_bright >= 0 &&
        failed_bright < kMinimumBaselinePixels && recovered_captured &&
        recovered_bright >= kMinimumRecoveredPixels && alive_after_length &&
        frame_closed_after_length && length_retry_pending &&
        length_retry_drained && recovered_length_captured &&
        recovered_length_bright >= kMinimumRecoveredPixels &&
        alive_after_cursor_oom && frame_closed_after_cursor_oom &&
        cursor_retry_pending && cursor_build_attempted && cursor_repainted &&
        queue_alive && queue_frame_closed && queue_retry_pending &&
        queue_builds_attempted && queue_drained && status_ready &&
        search_bar_valid && search_alive && search_frame_closed &&
        search_failed_captured && search_failed_bright > 0 &&
        search_recovered_captured && search_recovered_bright > 0 &&
        search_visible && prompt_alive && prompt_consumed && closed;

    std::printf(
        "window_text_oom ready=%d cursor_cell=%d cursor_nonempty=%d "
        "no_pending=%d baseline=%d failed=%d recovered=%d "
        "recovered_length=%d alive_oom=%d frame_closed=%d ready_after=%d "
        "body_retry=%d body_drain=%d alive_length=%d frame_closed_length=%d "
        "length_retry=%d length_drain=%d alive_cursor=%d "
        "frame_closed_cursor=%d cursor_retry=%d cursor_two_builds=%d cursor=%d "
        "queue_alive=%d queue_frame_closed=%d queue_retry=%d "
        "queue_two_builds=%d "
        "queue_drain=%d status=%d "
        "search_bar=%d search_alive=%d search_frame_closed=%d "
        "search_failed=%d search_recovered=%d search_visible=%d "
        "prompt_alive=%d prompt_consumed=%d close=%d exit=%d\n",
        ready_before ? 1 : 0,
        cursor_cell_set ? 1 : 0,
        cursor_cell_nonempty ? 1 : 0,
        no_pending_before_body ? 1 : 0,
        baseline_bright,
        failed_bright,
        recovered_bright,
        recovered_length_bright,
        alive_after_oom ? 1 : 0,
        frame_closed_after_oom ? 1 : 0,
        renderer_ready_after_oom ? 1 : 0,
        body_retry_pending ? 1 : 0,
        body_retry_drained ? 1 : 0,
        alive_after_length ? 1 : 0,
        frame_closed_after_length ? 1 : 0,
        length_retry_pending ? 1 : 0,
        length_retry_drained ? 1 : 0,
        alive_after_cursor_oom ? 1 : 0,
        frame_closed_after_cursor_oom ? 1 : 0,
        cursor_retry_pending ? 1 : 0,
        cursor_build_attempted ? 1 : 0,
        cursor_repainted ? 1 : 0,
        queue_alive ? 1 : 0,
        queue_frame_closed ? 1 : 0,
        queue_retry_pending ? 1 : 0,
        queue_builds_attempted ? 1 : 0,
        queue_drained ? 1 : 0,
        status_ready ? 1 : 0,
        search_bar_valid ? 1 : 0,
        search_alive ? 1 : 0,
        search_frame_closed ? 1 : 0,
        search_failed_bright,
        search_recovered_bright,
        search_visible ? 1 : 0,
        prompt_alive ? 1 : 0,
        prompt_consumed ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
