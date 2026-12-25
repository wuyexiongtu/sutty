#pragma once

#include <windows.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace sutty {

// P2-1/SUT-33: distinguish an oversized clipboard payload from an unavailable
// one so AppWindow can report the correct bounded status.
enum class ClipboardReadResult {
    kOk,
    kTooLarge,
    kUnavailable,
};

// P1-07b-4: UI-thread clipboard boundary. P1-07c-1 adds the Win32 adapter
// behind this interface; AppWindow still receives it by injection and never
// lets the worker touch the clipboard.
class Clipboard {
public:
    virtual ~Clipboard() = default;

    // max_chars counts UTF-16 code units excluding the terminating NUL. The
    // adapter must reject an oversized payload without materializing it.
    virtual ClipboardReadResult ReadText(HWND owner, std::wstring* text,
                                         std::wstring* error,
                                         std::size_t max_chars) = 0;
    virtual bool WriteText(HWND owner, std::wstring_view text,
                           std::wstring* error) = 0;
};

}  // namespace sutty
