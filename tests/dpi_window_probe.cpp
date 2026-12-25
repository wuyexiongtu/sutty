#include "app_window.h"

#include <cstdio>
#include <cstdlib>

namespace {

void PrintRect(const char* label, const RECT& rect) {
    std::printf(
        "%s=%ld,%ld,%ld,%ld\n",
        label,
        rect.left,
        rect.top,
        rect.right,
        rect.bottom);
}

void PrintWindowMetrics(const char* prefix, HWND hwnd, const sutty::ShellLayout& layout) {
    RECT window_rect{};
    RECT client_rect{};
    if (GetWindowRect(hwnd, &window_rect) == FALSE ||
        GetClientRect(hwnd, &client_rect) == FALSE) {
        std::printf("%s.rect_ok=false\n", prefix);
        return;
    }
    const int window_width = window_rect.right - window_rect.left;
    const int window_height = window_rect.bottom - window_rect.top;
    const int client_width = client_rect.right - client_rect.left;
    const int client_height = client_rect.bottom - client_rect.top;
    std::printf(
        "%s.window=%dx%d\n%s.client=%dx%d\n",
        prefix,
        window_width,
        window_height,
        prefix,
        client_width,
        client_height);
    std::printf(
        "%s.layout.valid=%d\n%s.layout.tab=%ld..%ld\n%s.layout.canvas=%ld..%ld\n%s.layout.status=%ld..%ld\n",
        prefix,
        layout.valid ? 1 : 0,
        prefix,
        layout.tab_strip.top,
        layout.tab_strip.bottom,
        prefix,
        layout.canvas.top,
        layout.canvas.bottom,
        prefix,
        layout.status_bar.top,
        layout.status_bar.bottom);
}

}  // namespace

int main(int argc, char** argv) {
    int requested_dpi = 96;
    if (argc > 1) {
        requested_dpi = std::atoi(argv[1]);
    }
    if (requested_dpi <= 0) {
        std::printf("invalid dpi\n");
        return 2;
    }

    // The probe is process-DPI-aware so WM_SETTINGCHANGE reads the live system
    // DPI (168 on the host) rather than the DPI-unaware virtualized value.
    SetProcessDPIAware();

    HINSTANCE instance = GetModuleHandleW(nullptr);
    sutty::AppWindow window(instance, sutty::win32::DpiMetrics{requested_dpi, requested_dpi});
    if (!window.Create(SW_HIDE)) {
        std::printf("create=false\n");
        return 1;
    }

    HWND hwnd = window.hwnd();
    HMENU menu = GetMenu(hwnd);
    const int menu_count = menu != nullptr ? GetMenuItemCount(menu) : -1;

    MINMAXINFO minmax{};
    SendMessageW(hwnd, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&minmax));

    std::printf("P1-02d DPI window probe\n");
    std::printf("requested_dpi=%dx%d\n", requested_dpi, requested_dpi);
    std::printf("menu_top_count=%d\n", menu_count);
    std::printf("min_track=%dx%d\n", minmax.ptMinTrackSize.x, minmax.ptMinTrackSize.y);
    PrintWindowMetrics("initial", hwnd, window.layout());

    const sutty::win32::DpiMetrics live_dpi = sutty::win32::DpiMetrics::QuerySystem();
    std::printf("live_dpi=%dx%d\n", live_dpi.dpi_x, live_dpi.dpi_y);
    const unsigned layouts_before = window.layout_count_for_testing();
    SendMessageW(hwnd, WM_SETTINGCHANGE, 0, 0);
    const unsigned layout_delta =
        window.layout_count_for_testing() - layouts_before;
    std::printf("settingchange_layouts=%u\n", layout_delta);

    MINMAXINFO after_minmax{};
    SendMessageW(hwnd, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&after_minmax));
    std::printf(
        "after_min_track=%dx%d\n",
        after_minmax.ptMinTrackSize.x,
        after_minmax.ptMinTrackSize.y);

    PrintWindowMetrics("after_settingchange", hwnd, window.layout());
    RECT after_client{};
    GetClientRect(hwnd, &after_client);
    const int after_width = after_client.right - after_client.left;
    const int after_height = after_client.bottom - after_client.top;
    const sutty::ShellMetrics live_metrics = sutty::ComputeShellMetrics(live_dpi);
    const bool client_positive = after_width > 0 && after_height > 0;
    const bool client_at_least_min =
        after_width >= live_metrics.minimum_client_width &&
        after_height >= live_metrics.minimum_client_height;
    std::printf("client_positive=%d\n", client_positive ? 1 : 0);
    std::printf("client_at_least_live_min=%d\n", client_at_least_min ? 1 : 0);
    // SUT-26: an unchanged DPI must produce no layout; a real DPI change may
    // produce exactly one (WM_SIZE from SetWindowPos), never two.
    const bool dpi_changed = requested_dpi != live_dpi.dpi_x || requested_dpi != live_dpi.dpi_y;
    const bool layout_deduped = dpi_changed ? layout_delta == 1 : layout_delta == 0;
    std::printf("layout_deduped=%d\n", layout_deduped ? 1 : 0);

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool alive = IsWindow(hwnd) != FALSE;
    std::printf("run_message_loop=%d\n", result);
    std::printf("window_after_close=%d\n", alive ? 1 : 0);

    return (client_positive && client_at_least_min && layout_deduped && !alive &&
            result == 0) ? 0 : 1;
}
