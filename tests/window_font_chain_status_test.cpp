// SUT-31: a failed font chain must be visible in the status bar instead of
// reporting STATUS: ready while the grid is only a placeholder.
#include "app_window.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace {

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

bool HasStatusPrefix(const std::wstring& text) {
    return text.rfind(L"STATUS:", 0) == 0;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_HIDE)) {
        std::printf("window_font_chain_status create=failed exit=1\n");
        return 1;
    }
    const HWND hwnd = window.hwnd();

    const bool ready_initially = window.text_chain_ready();
    const std::wstring initial_status = window.status_text_for_testing();
    const bool initial_ready_status =
        initial_status.empty() && !Contains(initial_status, L"unavailable");

    // Empty chain is rejected inside TextChain::Initialize and leaves
    // status().error = E_INVALIDARG. The window must not claim ready.
    const bool empty_chain_rejected = !window.set_text_chain_families_for_testing({});
    const bool unavailable = !window.text_chain_ready();
    const std::wstring unavailable_status = window.status_text_for_testing();
    const bool unavailable_visible =
        HasStatusPrefix(unavailable_status) &&
        Contains(unavailable_status, L"font chain unavailable") &&
        Contains(unavailable_status, L"0x80070057") &&
        !Contains(unavailable_status, L"STATUS: ready");

    const bool restored =
        window.set_text_chain_families_for_testing(sutty::render::TextChain::DefaultFamilies());
    const bool ready_again = restored && window.text_chain_ready();
    const std::wstring restored_status = window.status_text_for_testing();
    const bool restored_visible =
        restored_status.empty() && !Contains(restored_status, L"unavailable");

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;

    const bool pass = ready_initially && initial_ready_status && empty_chain_rejected &&
                      unavailable && unavailable_visible && ready_again &&
                      restored_visible && closed;
    std::printf(
        "window_font_chain_status initially_ready=%d initial_status=%d "
        "empty_rejected=%d unavailable=%d unavailable_status=%d "
        "restored=%d ready_again=%d restored_status=%d close=%d exit=%d\n",
        ready_initially ? 1 : 0,
        initial_ready_status ? 1 : 0,
        empty_chain_rejected ? 1 : 0,
        unavailable ? 1 : 0,
        unavailable_visible ? 1 : 0,
        restored ? 1 : 0,
        ready_again ? 1 : 0,
        restored_visible ? 1 : 0,
        closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
