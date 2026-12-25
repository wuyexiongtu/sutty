#pragma once

#include <windows.h>

#include <cstddef>
#include <string>

namespace sutty {

// P1-08a: UI-thread IME boundary. AppWindow never calls IMM32 directly; the
// backend is injected so window tests can drive message sequences with a fake
// and the Win32 implementation remains the only external IME dependency.
enum class ImeReadResult {
    kOk,
    kTooLarge,
    kUnavailable,
};

class ImeBackend {
public:
    virtual ~ImeBackend() = default;

    // attribute is GCS_COMPSTR or GCS_RESULTSTR. max_chars counts UTF-16 code
    // units. The implementation must not materialize a payload larger than
    // max_chars; it returns kTooLarge instead.
    virtual ImeReadResult ReadCompositionString(
        HWND owner,
        DWORD attribute,
        std::size_t max_chars,
        std::wstring* text) = 0;

    // P1-08b: GCS_CURSORPOS is a character offset, not a composition buffer.
    // max_chars is the current composition length; a cursor beyond it is
    // reported as kTooLarge so the caller can fall back to the string end.
    virtual ImeReadResult ReadCompositionCursor(
        HWND owner,
        std::size_t max_chars,
        std::size_t* cursor) = 0;

    // Both points are in client-area physical pixels.
    virtual bool SetCompositionWindow(HWND owner, POINT point) = 0;
    virtual bool SetCandidateWindow(HWND owner, POINT point) = 0;

    // Cancels the active composition, if any. Must be safe during teardown and
    // must not throw.
    virtual bool CancelComposition(HWND owner) noexcept = 0;
};

}  // namespace sutty
