// SUT-18/22/23/24: window-lifecycle level regression test.
// SUT-18  a second Create on a live AppWindow is refused and keeps the window
// SUT-22  the shell font is an owned, DPI-scaled clone of DEFAULT_GUI_FONT
// SUT-23  the fixed-colour brushes are cached and reused across paints
// SUT-24  a WM_NCCREATE with a null lparam is not dereferenced

#include "app_window.h"

#include <windows.h>

#include <cstdio>

namespace {

int AbsHeight(LONG height) {
    return height < 0 ? static_cast<int>(-height) : static_cast<int>(height);
}

bool GetLogFont(HFONT font, LOGFONTW* out) {
    return font != nullptr && out != nullptr &&
           GetObjectW(font, static_cast<int>(sizeof(*out)), out) ==
               static_cast<int>(sizeof(*out));
}

}  // namespace

int main() {
    SetProcessDPIAware();

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    int failures = 0;

    LOGFONTW stock{};
    const HFONT stock_font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    const bool have_stock = GetLogFont(stock_font, &stock);
    const int stock_height = have_stock ? AbsHeight(stock.lfHeight) : 0;

    // SUT-18 + SUT-24
    {
        sutty::AppWindow window(instance, sutty::win32::DpiMetrics::QuerySystem(), false);
        const bool first_create = window.Create(SW_HIDE);
        const HWND hwnd = window.hwnd();
        const LRESULT null_nccreate = SendMessageW(hwnd, WM_NCCREATE, 0, 0);
        const bool userdata_kept =
            hwnd != nullptr && GetWindowLongPtrW(hwnd, GWLP_USERDATA) != 0;

        const bool second_create = window.Create(SW_HIDE);
        const bool same_window =
            hwnd != nullptr && window.hwnd() == hwnd && IsWindow(hwnd) != FALSE;

        const bool ok = first_create && !second_create && same_window &&
                        null_nccreate == 0 && userdata_kept;
        std::printf(
            "lifecycle create_first=%d create_second=%d same_window=%d "
            "nccreate_null_refused=%d userdata_kept=%d\n",
            first_create ? 1 : 0,
            second_create ? 1 : 0,
            same_window ? 1 : 0,
            null_nccreate == 0 ? 1 : 0,
            userdata_kept ? 1 : 0);
        if (!ok) {
            ++failures;
        }
    }

    // SUT-22
    {
        const sutty::win32::DpiMetrics dpi{192, 192};
        sutty::AppWindow window(instance, dpi, false);
        const bool created = window.Create(SW_HIDE);
        LOGFONTW actual{};
        const bool have_actual = GetLogFont(window.text_font_for_testing(), &actual);
        const sutty::win32::DpiMetrics system = sutty::win32::DpiMetrics::QuerySystem();
        const int system_dpi = system.dpi_y > 0 ? system.dpi_y : 96;
        const int expected_height = MulDiv(stock_height, dpi.dpi_y, system_dpi);
        const int actual_height = have_actual ? AbsHeight(actual.lfHeight) : -1;
        const bool sign_kept = have_actual && have_stock &&
                               ((actual.lfHeight < 0) == (stock.lfHeight < 0));
        const bool ok = created && have_actual && expected_height > 0 &&
                        actual_height == expected_height && sign_kept;
        std::printf(
            "lifecycle font_created=%d font=%d stock_h=%d expected_h=%d "
            "actual_h=%d sign_kept=%d dpi=%d\n",
            created ? 1 : 0,
            have_actual ? 1 : 0,
            stock_height,
            expected_height,
            actual_height,
            sign_kept ? 1 : 0,
            dpi.dpi_y);
        if (!ok) {
            ++failures;
        }
    }

    // SUT-23
    {
        sutty::AppWindow window(instance, sutty::win32::DpiMetrics::QuerySystem(), false);
        const bool created = window.Create(SW_HIDE);
        window.layout_for_testing();
        const HDC dc = created ? CreateCompatibleDC(nullptr) : nullptr;
        if (dc != nullptr) {
            window.paint_gdi_for_testing(dc);
        }
        const int painted = window.brush_cache_count_for_testing();
        if (dc != nullptr) {
            window.paint_gdi_for_testing(dc);
            DeleteDC(dc);
        }
        const int repainted = window.brush_cache_count_for_testing();
        // The status strip contributes its system face and shadow brushes, so the
        // cache is one larger than the original fixed dark palette.
        const bool ok =
            created && dc != nullptr && painted >= 5 && painted <= 8 &&
            painted == repainted;
        std::printf(
            "lifecycle brushes_first=%d brushes_second=%d\n", painted, repainted);
        if (!ok) {
            ++failures;
        }
    }

    std::printf("lifecycle failures=%d exit=%d\n", failures, failures == 0 ? 0 : 1);
    return failures == 0 ? 0 : 1;
}
