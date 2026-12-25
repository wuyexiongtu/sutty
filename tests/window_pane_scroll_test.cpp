// P4-07 P2-3: per-pane wheel scrolling, scrollbar drag/hit-testing and
// alt-screen isolation. The focused extra pane must own its scroll state and
// worker requests without touching the active tab's primary pane.

#include "app_window.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::session::FrameSnapshotPtr;
using sutty::session::SessionError;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;

class FakeScrollWorker final : public SessionWorker {
public:
    explicit FakeScrollWorker(SessionObserver* observer) : observer_(observer) {}

    bool Start(SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (started_) {
                return false;
            }
            started_ = true;
            state_ = SessionState::kRunning;
        }
        if (observer_ != nullptr) {
            observer_->OnSessionNotification(SessionNotification::kStateChanged);
        }
        return true;
    }

    void RequestStop() noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::kClosed && state_ != SessionState::kFailed) {
            state_ = SessionState::kStopping;
        }
    }

    void SetPresentationActive(bool) noexcept override {}

    bool WaitForStopped(unsigned) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == SessionState::kClosed ||
               state_ == SessionState::kFailed;
    }

    bool PostInput(std::string_view, SessionError*) override { return false; }
    bool PostKey(const sutty::terminal::KeyEvent&, SessionError*) override {
        return false;
    }
    bool PostMouse(const sutty::terminal::MouseEvent&, SessionError*) override {
        return false;
    }
    bool PostResize(unsigned columns, unsigned rows,
                    SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        (void)columns;
        (void)rows;
        return true;
    }
    bool PostScroll(int offset, SessionError* error) override {
        if (error != nullptr) {
            error->Clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        scroll_requests_.push_back(offset);
        return true;
    }
    bool CopyText(const sutty::terminal::TextRange&, std::string*,
                  SessionError*) override {
        return false;
    }
    FrameSnapshotPtr TakeLatestFrame() noexcept override { return nullptr; }

    SessionStatus status() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        SessionStatus status;
        status.state = state_;
        return status;
    }

    void CompleteStop() {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = SessionState::kClosed;
    }

    std::vector<int> scroll_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scroll_requests_;
    }

private:
    SessionObserver* observer_ = nullptr;
    mutable std::mutex mutex_;
    bool started_ = false;
    SessionState state_ = SessionState::kIdle;
    std::vector<int> scroll_requests_;
};

void PumpMessages(HWND hwnd) {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
        if (message.message == WM_QUIT) {
            return;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    (void)hwnd;
}

bool CreateTestWindow(sutty::AppWindow* window) {
    if (!window->Create(SW_HIDE)) {
        return false;
    }
    window->layout_for_testing();
    return true;
}

struct PaneFixture {
    explicit PaneFixture(bool focus_extra) : window(GetModuleHandleW(nullptr),
                                                    sutty::win32::DpiMetrics{96, 96},
                                                    false) {
        ready = Initialize(focus_extra);
    }
    ~PaneFixture() {
        if (primary != nullptr) {
            primary->CompleteStop();
        }
        if (extra != nullptr) {
            extra->CompleteStop();
        }
    }

    bool Initialize(bool focus_extra) {
        if (!CreateTestWindow(&window)) {
            return false;
        }
        window.PrepareSessionTabForTesting(101);
        auto primary_owner = std::make_unique<FakeScrollWorker>(
            window.session_observer_for_testing());
        primary = primary_owner.get();
        if (!primary->Start(nullptr)) {
            return false;
        }
        window.AdoptSessionWorkerForTesting(std::move(primary_owner));
        PumpMessages(window.hwnd());

        if (window.SplitPaneForTesting(101, 102,
                                       sutty::SplitDirection::kRight,
                                       focus_extra) == nullptr) {
            return false;
        }
        auto extra_owner = std::make_unique<FakeScrollWorker>(
            window.pane_observer_for_testing(102));
        extra = extra_owner.get();
        if (!extra->Start(nullptr)) {
            return false;
        }
        if (!window.AdoptSessionWorkerOnPaneForTesting(102,
                                                       std::move(extra_owner))) {
            return false;
        }
        PumpMessages(window.hwnd());
        return window.focused_pane_id_for_tab_for_testing(101) ==
               (focus_extra ? 102u : 101u);
    }

    sutty::AppWindow window;
    FakeScrollWorker* primary = nullptr;
    FakeScrollWorker* extra = nullptr;
    bool ready = false;
};

void SendWheel(HWND hwnd, int delta) {
    RECT client{};
    POINT point{0, 0};
    if (GetClientRect(hwnd, &client) != FALSE) {
        point.x = (client.left + client.right) / 2;
        point.y = (client.top + client.bottom) / 2;
        ClientToScreen(hwnd, &point);
    }
    SendMessageW(hwnd, WM_MOUSEWHEEL,
                 MAKEWPARAM(0, static_cast<WORD>(delta)),
                 MAKELPARAM(point.x, point.y));
}

void SendMouse(HWND hwnd, UINT message, int x, int y) {
    SendMessageW(hwnd, message, 0, MAKELPARAM(x, y));
}

bool TestFocusedExtraWheelAndAltScreen() {
    PaneFixture fixture(true);
    if (!fixture.ready) {
        puts("FAIL fixture create for wheel");
        return false;
    }
    sutty::AppWindow& window = fixture.window;
    window.set_pane_scroll_for_testing(101, 120, 10, false);
    window.set_pane_scroll_for_testing(102, 60, 20, false);

    SendWheel(window.hwnd(), WHEEL_DELTA);
    const sutty::SessionTab* primary =
        window.session_pane_for_testing(101);
    const sutty::SessionTab* extra =
        window.session_pane_for_testing(102);
    const bool wheel_targets_extra =
        primary != nullptr && extra != nullptr &&
        fixture.primary->scroll_requests().empty() &&
        fixture.extra->scroll_requests().size() == 1 &&
        fixture.extra->scroll_requests()[0] == 23 &&
        extra->scroll_target_offset == 23 &&
        extra->scroll_target_pending &&
        primary->scroll_target_offset == 10 &&
        !primary->scroll_target_pending;

    // Half a notch is accumulated on the focused extra pane.
    SendWheel(window.hwnd(), WHEEL_DELTA / 2);
    const bool half_kept =
        fixture.extra->scroll_requests().size() == 1 &&
        extra->wheel_remainder == WHEEL_DELTA / 2;
    SendWheel(window.hwnd(), WHEEL_DELTA / 2);
    const bool second_half_scrolls =
        fixture.extra->scroll_requests().size() == 2 &&
        fixture.extra->scroll_requests()[1] == 26 &&
        extra->wheel_remainder == 0;

    // Extra pane entering alt-screen hides only its own scrollbar and ignores
    // wheel scrolling; the primary pane's state stays intact.
    window.set_pane_scroll_for_testing(102, 60, 26, true);
    const auto extra_alt_geom =
        window.scrollbar_geometry_for_pane_for_testing(102);
    const auto primary_geom =
        window.scrollbar_geometry_for_pane_for_testing(101);
    const std::size_t extra_before = fixture.extra->scroll_requests().size();
    SendWheel(window.hwnd(), WHEEL_DELTA);
    const bool extra_alt_isolated =
        !extra_alt_geom.visible && primary_geom.visible &&
        fixture.extra->scroll_requests().size() == extra_before &&
        extra->scroll_target_offset == 26 &&
        extra->wheel_remainder == 0 &&
        primary->scroll_target_offset == 10 &&
        !primary->alt_screen;

    // Primary alt-screen does not block the non-alt extra pane.
    window.set_pane_scroll_for_testing(101, 120, 10, true);
    window.set_pane_scroll_for_testing(102, 60, 26, false);
    SendWheel(window.hwnd(), WHEEL_DELTA);
    const bool primary_alt_does_not_block_extra =
        fixture.extra->scroll_requests().size() == extra_before + 1 &&
        fixture.extra->scroll_requests().back() == 29 &&
        primary->scroll_target_offset == 10 &&
        fixture.primary->scroll_requests().empty();

    if (!wheel_targets_extra || !half_kept || !second_half_scrolls ||
        !extra_alt_isolated || !primary_alt_does_not_block_extra) {
        puts("FAIL focused extra pane wheel/alt-screen isolation");
        return false;
    }
    return true;
}

bool TestFocusedExtraScrollbarDrag() {
    PaneFixture fixture(true);
    if (!fixture.ready) {
        puts("FAIL fixture create for scrollbar");
        return false;
    }
    sutty::AppWindow& window = fixture.window;
    window.set_pane_scroll_for_testing(101, 100, 10, false);
    window.set_pane_scroll_for_testing(102, 100, 40, false);

    const sutty::SessionTab* primary =
        window.session_pane_for_testing(101);
    const sutty::SessionTab* extra =
        window.session_pane_for_testing(102);
    const auto primary_geometry =
        window.scrollbar_geometry_for_pane_for_testing(101);
    const auto extra_geometry =
        window.scrollbar_geometry_for_pane_for_testing(102);
    if (primary == nullptr || extra == nullptr ||
        !primary_geometry.visible || !extra_geometry.visible) {
        puts("FAIL scrollbar geometries");
        return false;
    }

    const int primary_thumb_x =
        (primary_geometry.thumb.left + primary_geometry.thumb.right) / 2;
    const int primary_thumb_y =
        (primary_geometry.thumb.top + primary_geometry.thumb.bottom) / 2;
    SendMouse(window.hwnd(), WM_LBUTTONDOWN, primary_thumb_x,
              primary_thumb_y);
    // P4-07 P3-1: a left press inside a non-focused pane transfers focus
    // first, then the scrollbar handler uses the newly focused pane.
    const bool click_focus_primary =
        window.focused_pane_id_for_tab_for_testing(101) == 101 &&
        primary->scrollbar_drag_active && !extra->scrollbar_drag_active &&
        fixture.primary->scroll_requests().empty() &&
        fixture.extra->scroll_requests().empty();
    SendMouse(window.hwnd(), WM_LBUTTONUP, primary_thumb_x, primary_thumb_y);

    const int thumb_x =
        (extra_geometry.thumb.left + extra_geometry.thumb.right) / 2;
    const int thumb_y =
        (extra_geometry.thumb.top + extra_geometry.thumb.bottom) / 2;
    SendMouse(window.hwnd(), WM_LBUTTONDOWN, thumb_x, thumb_y);
    const bool drag_started =
        window.focused_pane_id_for_tab_for_testing(101) == 102 &&
        extra->scrollbar_drag_active && !primary->scrollbar_drag_active &&
        extra->scrollbar_drag_grab_px == thumb_y - extra_geometry.thumb.top &&
        GetCapture() == window.hwnd();

    SendMouse(window.hwnd(), WM_MOUSEMOVE, thumb_x, thumb_y + 20);
    const auto extra_requests = fixture.extra->scroll_requests();
    const int expected_drag_offset = sutty::app::ScrollbarOffsetFromThumbTop(
        extra_geometry, extra_geometry.thumb.top + 20);
    const bool drag_targets_extra =
        !extra_requests.empty() && extra_requests.back() != 40 &&
        extra_requests.back() == expected_drag_offset &&
        extra->scroll_target_offset == expected_drag_offset &&
        extra->scroll_target_pending &&
        fixture.primary->scroll_requests().empty() &&
        primary->scroll_target_offset == 10;

    SendMouse(window.hwnd(), WM_LBUTTONUP, thumb_x, thumb_y + 20);
    const bool drag_ended =
        !extra->scrollbar_drag_active && !primary->scrollbar_drag_active &&
        !primary->scroll_target_pending &&
        GetCapture() != window.hwnd();

    // Track clicks also use the focused extra pane's own page height.
    window.set_pane_scroll_for_testing(102, 100, 20, false);
    const std::size_t extra_before_track =
        fixture.extra->scroll_requests().size();
    const auto reset_geometry =
        window.scrollbar_geometry_for_pane_for_testing(102);
    const int track_x = (reset_geometry.track.left +
                         reset_geometry.track.right) / 2;
    const int track_above_y = reset_geometry.track.top + 1;
    SendMouse(window.hwnd(), WM_LBUTTONDOWN, track_x, track_above_y);
    const int rows = static_cast<int>(
        window.pane_grid_for_testing(101, 102).rows);
    const int expected_page = rows > 1 ? rows - 1 : 1;
    const auto track_requests = fixture.extra->scroll_requests();
    const bool track_uses_extra_page =
        track_requests.size() == extra_before_track + 1 &&
        track_requests.back() == std::min(100, 20 + expected_page) &&
        fixture.primary->scroll_requests().empty() &&
        !extra->scrollbar_drag_active;

    if (!click_focus_primary || !drag_started || !drag_targets_extra ||
        !drag_ended || !track_uses_extra_page) {
        puts("FAIL focused extra pane scrollbar drag/track");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    if (!TestFocusedExtraWheelAndAltScreen()) {
        return 1;
    }
    if (!TestFocusedExtraScrollbarDrag()) {
        return 1;
    }
    puts("pane_scroll=ok");
    return 0;
}