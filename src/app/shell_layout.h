#pragma once

#include <windows.h>

#include "dpi.h"

namespace sutty {

inline constexpr int kTabStripHeightDip = 28;
inline constexpr int kSearchBarHeightDip = 30;
inline constexpr int kStatusBarHeightDip = 24;
inline constexpr int kMinimumClientWidthDip = 640;
inline constexpr int kMinimumClientHeightDip = 400;

struct ShellMetrics {
    int tab_strip_height = 0;
    int status_bar_height = 0;
    int minimum_client_width = 0;
    int minimum_client_height = 0;
};

struct ShellLayout {
    RECT tab_strip{};
    RECT search_bar{};
    RECT canvas{};
    RECT status_bar{};
    bool valid = false;
};

ShellMetrics ComputeShellMetrics(const win32::DpiMetrics& dpi) noexcept;
ShellLayout ComputeShellLayout(
    int client_width,
    int client_height,
    const win32::DpiMetrics& dpi,
    bool search_visible = false) noexcept;

}  // namespace sutty
