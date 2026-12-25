#include "d2d_renderer.h"

#include <d2d1helper.h>
#include <windows.h>

#include <cstdio>

namespace {

constexpr const wchar_t* kClassName = L"SuttyD2DRendererSmoke";

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void PumpOne() {
    MSG message = {};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
        if (message.message == WM_QUIT) {
            return;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

bool DrawFrame(sutty::render::D2DRenderer& renderer, unsigned width, unsigned height,
               const D2D1_COLOR_F& color) {
    if (!renderer.BeginFrame()) {
        return false;
    }

    renderer.FillRect(
        D2D1::RectF(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)),
        color);
    return renderer.EndFrame() == sutty::render::FrameResult::kOk;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    WNDCLASSW window_class = {};
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = kClassName;

    if (RegisterClassW(&window_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        std::printf("d2d_smoke register-class=failed error=%lu exit=1\n", GetLastError());
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, kClassName, L"sutty D2DRenderer smoke", WS_OVERLAPPED,
                                -2000, -2000, 320, 200, nullptr, nullptr,
                                window_class.hInstance, nullptr);
    if (hwnd == nullptr) {
        std::printf("d2d_smoke create-window=failed error=%lu exit=1\n", GetLastError());
        UnregisterClassW(kClassName, window_class.hInstance);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    PumpOne();

    RECT client = {};
    GetClientRect(hwnd, &client);
    const unsigned width = static_cast<unsigned>(client.right - client.left);
    const unsigned height = static_cast<unsigned>(client.bottom - client.top);

    sutty::render::D2DRenderer renderer;
    const bool initialized = renderer.Initialize(hwnd, width, height);
    bool frame_ok = false;
    bool resize_ok = false;
    bool recreate_ok = false;

    if (initialized) {
        frame_ok = DrawFrame(renderer, width, height,
                             D2D1::ColorF(0.05f, 0.06f, 0.08f, 1.0f));
    }

    if (frame_ok) {
        resize_ok = renderer.Resize(640, 400);
        if (resize_ok) {
            resize_ok = DrawFrame(renderer, 640, 400,
                                  D2D1::ColorF(0.10f, 0.12f, 0.15f, 1.0f));
        }
    }

    if (resize_ok) {
        renderer.DiscardTarget();
        recreate_ok = !renderer.ready() &&
                      renderer.state() == sutty::render::RendererState::kNoTarget &&
                      !renderer.software_target();
        if (recreate_ok) {
            recreate_ok = DrawFrame(renderer, 640, 400,
                                    D2D1::ColorF(0.14f, 0.16f, 0.20f, 1.0f));
        }
    }

    sutty::render::D2DRenderer invalid;
    const bool invalid_hr_ok = invalid.Initialize(nullptr, 320, 200) == false &&
                               invalid.last_hr() == E_INVALIDARG;
    const bool fallback_ok = invalid_hr_ok && !invalid.ready() && !invalid.software_target();

    // R8: state rejections on the frame API keep the diagnostic that explains
    // the state instead of overwriting it with E_FAIL.
    const bool begin_state = !invalid.BeginFrame();
    const long begin_hr = invalid.last_hr();
    invalid.FillRect(D2D1::RectF(0.0f, 0.0f, 1.0f, 1.0f),
                     D2D1::ColorF(D2D1::ColorF::White));
    const long fill_hr = invalid.last_hr();
    const bool end_state =
        invalid.EndFrame() == sutty::render::FrameResult::kUnavailable;
    const long end_hr = invalid.last_hr();
    const bool state_diagnostic_ok =
        begin_state && begin_hr == E_INVALIDARG && fill_hr == E_INVALIDARG &&
        end_state && end_hr == E_INVALIDARG;

    const bool ready = renderer.ready();
    const bool software = renderer.software_target();
    bool failure_ok = false;
    if (recreate_ok) {
        renderer.DiscardTarget();
        DestroyWindow(hwnd);
        hwnd = nullptr;

        const bool first_failure =
            !renderer.Resize(320, 200) &&
            renderer.state() == sutty::render::RendererState::kNoTarget;
        const bool second_failure =
            !renderer.Resize(320, 200) &&
            renderer.state() == sutty::render::RendererState::kNoTarget;
        const bool third_failure =
            !renderer.Resize(320, 200) &&
            renderer.state() == sutty::render::RendererState::kUnavailable &&
            renderer.last_hr() == E_INVALIDARG;
        // SUT-20: once unavailable, Resize must not accept or record a new size,
        // and must keep the diagnostic that explains the state.
        const bool rejected_resize =
            !renderer.Resize(400, 300) && renderer.width() == 320 && renderer.height() == 200 &&
            renderer.last_hr() == E_INVALIDARG &&
            renderer.state() == sutty::render::RendererState::kUnavailable;
        failure_ok = first_failure && second_failure && third_failure && rejected_resize;
    }

    const bool pass = initialized && ready && software && frame_ok && resize_ok &&
                      recreate_ok && failure_ok && fallback_ok &&
                      state_diagnostic_ok;

    renderer.Shutdown();
    // SUT-25: a shut-down renderer reports E_NOTIMPL, not a success code, and
    // resets size/state so a caller cannot mistake it for a live target.
    const bool shutdown_ok =
        renderer.state() == sutty::render::RendererState::kUninitialized &&
        renderer.last_hr() == E_NOTIMPL && renderer.width() == 0 &&
        renderer.height() == 0 && !renderer.ready();
    if (!shutdown_ok) {
        std::printf("d2d_smoke shutdown_contract=fail\n");
    }
    const bool all_pass = pass && shutdown_ok;
    if (hwnd != nullptr) {
        DestroyWindow(hwnd);
    }
    UnregisterClassW(kClassName, window_class.hInstance);

    std::printf(
        "d2d_smoke ready=%d software=%d frame=%s resize=%s recreate=%s failure=%s fallback=%s state_diag=%s shutdown=%s exit=%d\n",
        ready ? 1 : 0, software ? 1 : 0, frame_ok ? "ok" : "fail",
        resize_ok ? "ok" : "fail", recreate_ok ? "ok" : "fail",
        failure_ok ? "ok" : "fail", fallback_ok ? "ok" : "fail",
        state_diagnostic_ok ? "ok" : "fail",
        shutdown_ok ? "ok" : "fail", all_pass ? 0 : 1);
    return all_pass ? 0 : 1;
}
