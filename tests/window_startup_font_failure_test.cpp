// SUT-31: a missing monospace metric font must fail before any window or grid
// is created, and the startup error must tell the user what to install.
#include "app_window.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace {

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

}  // namespace

int main() {
    SetProcessDPIAware();

    sutty::AppWindow blocked(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, true);
    // Simulate a machine whose metric fonts are absent. Initialize fails with
    // ERROR_FILE_NOT_FOUND before AppWindow::Create is called.
    const bool chain_broken =
        !blocked.set_text_chain_families_for_testing({L"sutty test missing font"});
    const bool status_missing_metric = !blocked.text_chain_status().metric_font_ready;
    const bool status_error =
        blocked.text_chain_status().error == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);

    const bool create_rejected = !blocked.Create(SW_HIDE);
    const std::wstring startup_error = blocked.startup_error();
    const bool specific_error =
        Contains(startup_error, L"Consolas") &&
        Contains(startup_error, L"Courier New") &&
        Contains(startup_error, L"0x80070002");
    const bool no_side_effects =
        blocked.hwnd() == nullptr &&
        blocked.menu() == nullptr &&
        !blocked.grid_valid() &&
        !blocked.d2d_ready();

    // A normal chain must still create and close a window; the startup guard
    // must not turn a missing-font check into a general startup prohibition.
    sutty::AppWindow normal(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, true);
    const bool normal_created = normal.Create(SW_HIDE);
    bool normal_closed = false;
    if (normal_created) {
        PostMessageW(normal.hwnd(), WM_CLOSE, 0, 0);
        normal_closed = normal.RunMessageLoop() == 0 && IsWindow(normal.hwnd()) == FALSE;
    }

    const bool pass =
        chain_broken && status_missing_metric && status_error &&
        create_rejected && specific_error && no_side_effects &&
        normal_created && normal_closed;

    std::printf(
        "window_startup_font_failure chain_broken=%d status_missing_metric=%d "
        "status_error=%d create_rejected=%d error_specific=%d no_side_effects=%d "
        "normal_created=%d normal_closed=%d exit=%d\n",
        chain_broken ? 1 : 0,
        status_missing_metric ? 1 : 0,
        status_error ? 1 : 0,
        create_rejected ? 1 : 0,
        specific_error ? 1 : 0,
        no_side_effects ? 1 : 0,
        normal_created ? 1 : 0,
        normal_closed ? 1 : 0,
        pass ? 0 : 1);

    return pass ? 0 : 1;
}
