#include "d2d_renderer.h"

#include <windows.h>

#include <cstdio>

namespace {

constexpr const wchar_t* kClassName = L"SuttyD2DFrameFailureTest";

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

struct Attempt {
    bool began = false;
    sutty::render::FrameResult result = sutty::render::FrameResult::kUnavailable;
};

Attempt RunFrame(sutty::render::D2DRenderer& renderer) {
    Attempt attempt;
    attempt.began = renderer.BeginFrame();
    if (attempt.began) {
        attempt.result = renderer.EndFrame();
    }
    return attempt;
}

}  // namespace

int main() {
    WNDCLASSW window_class = {};
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = kClassName;

    if (RegisterClassW(&window_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        std::printf("d2d_frame_failure register-class=failed error=%lu exit=1\n",
                    GetLastError());
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, kClassName, L"Sutty D2D frame failure test",
                                WS_OVERLAPPED, -2000, -2000, 320, 200, nullptr, nullptr,
                                window_class.hInstance, nullptr);
    if (hwnd == nullptr) {
        std::printf("d2d_frame_failure create-window=failed error=%lu exit=1\n",
                    GetLastError());
        UnregisterClassW(kClassName, window_class.hInstance);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    RECT client = {};
    GetClientRect(hwnd, &client);
    const unsigned width = static_cast<unsigned>(client.right - client.left);
    const unsigned height = static_cast<unsigned>(client.bottom - client.top);

    sutty::render::D2DRenderer renderer;
    const bool initialized = renderer.Initialize(hwnd, width, height);
    renderer.SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);

    const auto first = RunFrame(renderer);
    const auto second = RunFrame(renderer);
    const auto third = RunFrame(renderer);
    const bool begin_blocked = renderer.BeginFrame();

    const bool limit_ok =
        initialized &&
        first.began && first.result == sutty::render::FrameResult::kRetry &&
        second.began && second.result == sutty::render::FrameResult::kRetry &&
        third.began && third.result == sutty::render::FrameResult::kUnavailable &&
        renderer.state() == sutty::render::RendererState::kUnavailable &&
        !begin_blocked;

    sutty::render::D2DRenderer reset_renderer;
    const bool reset_initialized = reset_renderer.Initialize(hwnd, width, height);
    reset_renderer.SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);

    const auto reset_before_success_1 = RunFrame(reset_renderer);
    const auto reset_before_success_2 = RunFrame(reset_renderer);

    // A successful frame must clear the consecutive-frame budget; otherwise the
    // next two retries would already be unavailable.
    reset_renderer.SetEndDrawResultForTesting(S_OK);
    const auto success = RunFrame(reset_renderer);
    reset_renderer.DiscardTarget();
    reset_renderer.SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);

    const auto after_reset_1 = RunFrame(reset_renderer);
    const auto after_reset_2 = RunFrame(reset_renderer);
    const auto after_reset_3 = RunFrame(reset_renderer);

    const bool reset_ok =
        reset_initialized &&
        reset_before_success_1.began &&
        reset_before_success_1.result == sutty::render::FrameResult::kRetry &&
        reset_before_success_2.began &&
        reset_before_success_2.result == sutty::render::FrameResult::kRetry &&
        success.began && success.result == sutty::render::FrameResult::kOk &&
        after_reset_1.began && after_reset_1.result == sutty::render::FrameResult::kRetry &&
        after_reset_2.began && after_reset_2.result == sutty::render::FrameResult::kRetry &&
        after_reset_3.began && after_reset_3.result == sutty::render::FrameResult::kUnavailable &&
        reset_renderer.state() == sutty::render::RendererState::kUnavailable;

    // SUT-20: a renderer parked in kUnavailable rejects Resize without touching
    // the requested size and without replacing the diagnostic.
    sutty::render::D2DRenderer resize_renderer;
    const bool resize_initialized = resize_renderer.Initialize(hwnd, width, height);
    resize_renderer.SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);
    const auto resize_frame_1 = RunFrame(resize_renderer);
    const auto resize_frame_2 = RunFrame(resize_renderer);
    const auto resize_frame_3 = RunFrame(resize_renderer);

    const unsigned size_width = resize_renderer.width();
    const unsigned size_height = resize_renderer.height();
    const bool resize_rejected =
        resize_initialized &&
        resize_frame_1.result == sutty::render::FrameResult::kRetry &&
        resize_frame_2.result == sutty::render::FrameResult::kRetry &&
        resize_frame_3.result == sutty::render::FrameResult::kUnavailable &&
        resize_renderer.state() == sutty::render::RendererState::kUnavailable &&
        !resize_renderer.Resize(400, 300) &&
        resize_renderer.width() == size_width && resize_renderer.height() == size_height &&
        resize_renderer.last_hr() == D2DERR_RECREATE_TARGET &&
        resize_renderer.state() == sutty::render::RendererState::kUnavailable;

    // SUT-19: explicit recovery from kUnavailable succeeds, clears the failure
    // budget, and a fresh budget is re-armed afterwards.
    resize_renderer.SetEndDrawResultForTesting(S_OK);
    const bool recovered = resize_renderer.TryRecover(hwnd, width, height);
    const auto recovered_frame = RunFrame(resize_renderer);
    const bool recovered_ok =
        recovered && resize_renderer.ready() &&
        resize_renderer.width() == width && resize_renderer.height() == height &&
        recovered_frame.began && recovered_frame.result == sutty::render::FrameResult::kOk;

    resize_renderer.SetEndDrawResultForTesting(D2DERR_RECREATE_TARGET);
    const auto rearm_1 = RunFrame(resize_renderer);
    const auto rearm_2 = RunFrame(resize_renderer);
    const auto rearm_3 = RunFrame(resize_renderer);
    const bool budget_rearmed =
        rearm_1.result == sutty::render::FrameResult::kRetry &&
        rearm_2.result == sutty::render::FrameResult::kRetry &&
        rearm_3.result == sutty::render::FrameResult::kUnavailable;

    // A failed recovery must stay kUnavailable (never kNoTarget), otherwise
    // WM_PAINT would retry target creation on every frame.
    const bool failed_recover = !resize_renderer.TryRecover(nullptr, width, height) &&
                                resize_renderer.state() ==
                                    sutty::render::RendererState::kUnavailable &&
                                !resize_renderer.BeginFrame();
    sutty::render::D2DRenderer uninitialized_renderer;
    const bool uninitialized_recover =
        !uninitialized_renderer.TryRecover(hwnd, width, height) &&
        uninitialized_renderer.state() == sutty::render::RendererState::kUninitialized;

    // SUT-20: Resize during an open frame is a state rejection; it keeps the
    // frame's diagnostic and the requested size, and the frame still ends.
    sutty::render::D2DRenderer frame_renderer;
    bool frame_resize_ok = false;
    if (frame_renderer.Initialize(hwnd, width, height) && frame_renderer.BeginFrame()) {
        const HRESULT before = frame_renderer.last_hr();
        const unsigned frame_width = frame_renderer.width();
        const bool rejected = !frame_renderer.Resize(400, 300);
        frame_resize_ok = rejected && frame_renderer.last_hr() == before &&
                          frame_renderer.width() == frame_width &&
                          frame_renderer.EndFrame() == sutty::render::FrameResult::kOk;
    }

    // AUD-71: Initialize/DiscardTarget/zero-size Resize during an open frame
    // must not release the in-use target; the frame still ends cleanly.
    sutty::render::D2DRenderer init_frame_renderer;
    bool init_frame_ok = false;
    if (init_frame_renderer.Initialize(hwnd, width, height) &&
        init_frame_renderer.BeginFrame()) {
        const unsigned frame_width = init_frame_renderer.width();
        const unsigned frame_height = init_frame_renderer.height();
        const HRESULT before = init_frame_renderer.last_hr();
        const bool init_rejected =
            !init_frame_renderer.Initialize(hwnd, width + 1, height + 1);
        const bool init_preserved =
            init_rejected && init_frame_renderer.in_frame_for_testing() &&
            init_frame_renderer.ready() &&
            init_frame_renderer.width() == frame_width &&
            init_frame_renderer.height() == frame_height &&
            init_frame_renderer.last_hr() == before;

        init_frame_renderer.DiscardTarget();
        const bool discard_preserved =
            init_frame_renderer.in_frame_for_testing() &&
            init_frame_renderer.ready() &&
            init_frame_renderer.width() == frame_width &&
            init_frame_renderer.last_hr() == before;

        const bool zero_resize_rejected = !init_frame_renderer.Resize(0, 0);
        const bool zero_resize_preserved =
            zero_resize_rejected && init_frame_renderer.in_frame_for_testing() &&
            init_frame_renderer.ready() &&
            init_frame_renderer.width() == frame_width &&
            init_frame_renderer.last_hr() == before;

        init_frame_ok =
            init_preserved && discard_preserved && zero_resize_preserved &&
            init_frame_renderer.EndFrame() == sutty::render::FrameResult::kOk;
    }

    // AUD-17: non-RECREATE EndDraw failures must consume the same consecutive
    // frame budget and park the renderer instead of rebuilding every frame.
    sutty::render::D2DRenderer hard_renderer;
    const bool hard_initialized = hard_renderer.Initialize(hwnd, width, height);
    hard_renderer.SetEndDrawResultForTesting(E_FAIL);
    const auto hard_1 = RunFrame(hard_renderer);
    const auto hard_2 = RunFrame(hard_renderer);
    const auto hard_3 = RunFrame(hard_renderer);
    const auto hard_4 = RunFrame(hard_renderer);
    const bool hard_budget_ok =
        hard_initialized &&
        hard_1.began && hard_1.result == sutty::render::FrameResult::kUnavailable &&
        hard_2.began && hard_2.result == sutty::render::FrameResult::kUnavailable &&
        hard_3.began && hard_3.result == sutty::render::FrameResult::kUnavailable &&
        !hard_4.began &&
        hard_renderer.state() == sutty::render::RendererState::kUnavailable &&
        hard_renderer.last_hr() == E_FAIL;

    // A successful frame clears the hard-failure budget; recovery re-arms it.
    hard_renderer.SetEndDrawResultForTesting(S_OK);
    const bool hard_recovered = hard_renderer.TryRecover(hwnd, width, height);
    hard_renderer.SetEndDrawResultForTesting(E_FAIL);
    const auto hard_reset_1 = RunFrame(hard_renderer);
    const auto hard_reset_2 = RunFrame(hard_renderer);
    hard_renderer.SetEndDrawResultForTesting(S_OK);
    const auto hard_success = RunFrame(hard_renderer);
    hard_renderer.SetEndDrawResultForTesting(E_FAIL);
    const auto hard_after_1 = RunFrame(hard_renderer);
    const auto hard_after_2 = RunFrame(hard_renderer);
    const bool hard_after_2_live =
        hard_renderer.state() != sutty::render::RendererState::kUnavailable;
    const auto hard_after_3 = RunFrame(hard_renderer);
    const bool hard_reset_ok =
        hard_recovered &&
        hard_reset_1.began && hard_reset_2.began &&
        hard_success.began && hard_success.result == sutty::render::FrameResult::kOk &&
        hard_after_1.began && hard_after_2.began && hard_after_2_live &&
        hard_after_3.began &&
        hard_after_3.result == sutty::render::FrameResult::kUnavailable &&
        hard_renderer.state() == sutty::render::RendererState::kUnavailable;

    const bool pass = limit_ok && reset_ok && resize_rejected && recovered_ok && budget_rearmed &&
                      failed_recover && uninitialized_recover && frame_resize_ok &&
                      init_frame_ok && hard_budget_ok && hard_reset_ok;
    std::printf(
        "d2d_frame_failure limit=%s reset=%s resize=%s recover=%s rearm=%s "
        "recover_fail=%s frame_resize=%s init_frame=%s hard_budget=%s hard_reset=%s "
        "state=%d exit=%d\n",
        limit_ok ? "ok" : "fail", reset_ok ? "ok" : "fail",
        resize_rejected ? "ok" : "fail", recovered_ok ? "ok" : "fail",
        budget_rearmed ? "ok" : "fail", failed_recover ? "ok" : "fail",
        frame_resize_ok ? "ok" : "fail", init_frame_ok ? "ok" : "fail",
        hard_budget_ok ? "ok" : "fail", hard_reset_ok ? "ok" : "fail",
        static_cast<int>(renderer.state()), pass ? 0 : 1);

    renderer.Shutdown();
    reset_renderer.Shutdown();
    resize_renderer.Shutdown();
    frame_renderer.Shutdown();
    init_frame_renderer.Shutdown();
    hard_renderer.Shutdown();
    DestroyWindow(hwnd);
    UnregisterClassW(kClassName, window_class.hInstance);
    return pass ? 0 : 1;
}
