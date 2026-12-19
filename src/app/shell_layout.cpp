#include "shell_layout.h"

#include <algorithm>

namespace sutty {

ShellMetrics ComputeShellMetrics(const win32::DpiMetrics& dpi) noexcept {
    ShellMetrics metrics;
    metrics.tab_strip_height = dpi.ScaleDipY(kTabStripHeightDip);
    metrics.status_bar_height = dpi.ScaleDipY(kStatusBarHeightDip);
    metrics.minimum_client_width = dpi.ScaleDipX(kMinimumClientWidthDip);
    metrics.minimum_client_height = dpi.ScaleDipY(kMinimumClientHeightDip);
    return metrics;
}

ShellLayout ComputeShellLayout(
    int client_width,
    int client_height,
    const win32::DpiMetrics& dpi,
    bool search_visible) noexcept {
    ShellLayout layout;
    if (client_width <= 0 || client_height <= 0) {
        return layout;
    }

    const ShellMetrics metrics = ComputeShellMetrics(dpi);
    const int tab_height = std::min(metrics.tab_strip_height, client_height);
    const int status_height =
        std::min(metrics.status_bar_height, client_height - tab_height);
    const int canvas_bottom = client_height - status_height;
    int canvas_top = tab_height;
    if (search_visible && canvas_bottom > tab_height) {
        const int search_height = std::min(
            dpi.ScaleDipY(kSearchBarHeightDip), canvas_bottom - tab_height);
        layout.search_bar =
            RECT{0, tab_height, client_width, tab_height + search_height};
        canvas_top = layout.search_bar.bottom;
    }

    layout.tab_strip = RECT{0, 0, client_width, tab_height};
    layout.canvas = RECT{0, canvas_top, client_width, canvas_bottom};
    layout.status_bar = RECT{0, canvas_bottom, client_width, client_height};
    layout.valid = true;
    return layout;
}

}  // namespace sutty
