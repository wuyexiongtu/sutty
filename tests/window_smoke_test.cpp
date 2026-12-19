#include "app_window.h"

#include <cstdio>

int main() {
    sutty::AppWindow window(GetModuleHandleW(nullptr));
    if (!window.Create(SW_HIDE)) {
        std::printf("create=false\n");
        return 1;
    }

    HWND hwnd = window.hwnd();
    HMENU menu = GetMenu(hwnd);
    const bool window_alive = IsWindow(hwnd) != FALSE;
    const bool menu_present = menu != nullptr;
    const int menu_count = menu_present ? GetMenuItemCount(menu) : -1;

    RECT client{};
    const bool client_ok =
        GetClientRect(hwnd, &client) != FALSE &&
        client.right - client.left > 0 &&
        client.bottom - client.top > 0;

    MINMAXINFO minmax{};
    SendMessageW(hwnd, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&minmax));
    const bool min_track_ok =
        minmax.ptMinTrackSize.x > 0 && minmax.ptMinTrackSize.y > 0;

    const bool grid_ok =
        window.grid_valid() &&
        window.grid_columns() > 0 &&
        window.grid_rows() > 0 &&
        window.cursor_row() < window.grid_rows() &&
        window.cursor_column() < window.grid_columns() &&
        window.cursor_visible();

    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const int result = window.RunMessageLoop();
    const bool closed = IsWindow(hwnd) == FALSE && result == 0;
    const bool menu_cleared = window.menu() == nullptr;

    std::printf(
        "window_smoke alive=%d menu=%d top_menu=%d client=%ldx%ld min_track=%ldx%ld "
        "grid=%ux%u menu_cleared=%d close=%d exit=%d\n",
        window_alive ? 1 : 0,
        menu_present ? 1 : 0,
        menu_count,
        client.right - client.left,
        client.bottom - client.top,
        minmax.ptMinTrackSize.x,
        minmax.ptMinTrackSize.y,
        window.grid_columns(),
        window.grid_rows(),
        menu_cleared ? 1 : 0,
        closed ? 1 : 0,
        result);

    return window_alive && menu_present && menu_count == 5 && client_ok && min_track_ok &&
                   grid_ok && menu_cleared && closed
        ? 0
        : 1;
}
