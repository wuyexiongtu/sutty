#pragma once

#include "clipboard.h"

namespace sutty {

// P1-07c-1: Win32 CF_UNICODETEXT adapter. The caller owns the UI-thread
// contract; this class only performs one clipboard operation at a time.
class Win32Clipboard final : public Clipboard {
public:
    ClipboardReadResult ReadText(HWND owner, std::wstring* text,
                                 std::wstring* error,
                                 std::size_t max_chars) override;
    bool WriteText(HWND owner, std::wstring_view text,
                   std::wstring* error) override;

#ifdef SUTTY_D2D_TEST_HOOKS
    // Exercises the bounded parser with an existing global-memory block,
    // without touching the interactive clipboard.
    static ClipboardReadResult ReadTextFromGlobalForTesting(
        HANDLE handle, std::size_t max_chars, std::wstring* text,
        std::wstring* error);
#endif
};

}  // namespace sutty
