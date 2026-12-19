#pragma once

#include <windows.h>

namespace sutty {

class Clipboard;

struct InfoDialogOptions {
    const wchar_t* title = nullptr;
    const wchar_t* body = nullptr;
    // When non-null a "复制信息" button is shown; the text is copied verbatim.
    const wchar_t* copy_text = nullptr;
    Clipboard* clipboard = nullptr;
    short width_dlu = 360;
    short height_dlu = 210;
};

// Read-only modal dialog built from an in-memory template. Enter/Esc/WM_CLOSE
// all close it; the caller owns modal depth around the call.
bool ShowInfoDialog(HWND owner, const InfoDialogOptions& options);

// Dialog DPI used for scaling and for the About summary line.
int InfoDialogDpi(HWND hwnd);

}  // namespace sutty