#pragma once

#include "ime_backend.h"

namespace sutty {

// P1-08a: Win32 IMM32 adapter. Stateless; each operation acquires and releases
// the input context on the UI thread.
class Win32ImeBackend final : public ImeBackend {
public:
    ImeReadResult ReadCompositionString(HWND owner,
                                        DWORD attribute,
                                        std::size_t max_chars,
                                        std::wstring* text) override;
    ImeReadResult ReadCompositionCursor(HWND owner,
                                        std::size_t max_chars,
                                        std::size_t* cursor) override;
    bool SetCompositionWindow(HWND owner, POINT point) override;
    bool SetCandidateWindow(HWND owner, POINT point) override;
    bool CancelComposition(HWND owner) noexcept override;
};

}  // namespace sutty
