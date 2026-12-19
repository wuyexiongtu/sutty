#include "ime_backend_win32.h"

#include <imm.h>

namespace sutty {
namespace {

class ImeContext {
public:
    explicit ImeContext(HWND owner) noexcept : owner_(owner) {
        if (owner_ != nullptr) {
            handle_ = ImmGetContext(owner_);
        }
    }

    ~ImeContext() {
        if (handle_ != nullptr) {
            ImmReleaseContext(owner_, handle_);
        }
    }

    ImeContext(const ImeContext&) = delete;
    ImeContext& operator=(const ImeContext&) = delete;

    HIMC handle() const noexcept { return handle_; }

private:
    HWND owner_ = nullptr;
    HIMC handle_ = nullptr;
};

}  // namespace

ImeReadResult Win32ImeBackend::ReadCompositionString(
    HWND owner,
    DWORD attribute,
    std::size_t max_chars,
    std::wstring* text) {
    if (text == nullptr) {
        return ImeReadResult::kUnavailable;
    }
    text->clear();

    ImeContext context(owner);
    if (context.handle() == nullptr) {
        return ImeReadResult::kUnavailable;
    }

    const LONG bytes =
        ImmGetCompositionStringW(context.handle(), attribute, nullptr, 0);
    if (bytes < 0) {
        return ImeReadResult::kUnavailable;
    }
    if (bytes == 0) {
        return ImeReadResult::kOk;
    }
    if ((bytes & 1) != 0) {
        return ImeReadResult::kUnavailable;
    }

    const std::size_t chars = static_cast<std::size_t>(bytes) / sizeof(wchar_t);
    if (chars > max_chars) {
        return ImeReadResult::kTooLarge;
    }

    std::wstring value(chars, L'\0');
    const LONG copied = ImmGetCompositionStringW(
        context.handle(), attribute, value.data(), bytes);
    if (copied != bytes) {
        return ImeReadResult::kUnavailable;
    }

    text->assign(value.data(), value.size());
    return ImeReadResult::kOk;
}

ImeReadResult Win32ImeBackend::ReadCompositionCursor(
    HWND owner,
    std::size_t max_chars,
    std::size_t* cursor) {
    if (cursor == nullptr) {
        return ImeReadResult::kUnavailable;
    }
    *cursor = 0;

    ImeContext context(owner);
    if (context.handle() == nullptr) {
        return ImeReadResult::kUnavailable;
    }

    // For GCS_CURSORPOS the return value is the character offset; lpBuf and
    // dwBufLen are ignored. It is not a byte count and must not be passed
    // through the string-buffer path above.
    const LONG position =
        ImmGetCompositionStringW(context.handle(), GCS_CURSORPOS, nullptr, 0);
    if (position < 0) {
        return ImeReadResult::kUnavailable;
    }
    const std::size_t offset = static_cast<std::size_t>(position);
    if (offset > max_chars) {
        return ImeReadResult::kTooLarge;
    }
    *cursor = offset;
    return ImeReadResult::kOk;
}

bool Win32ImeBackend::SetCompositionWindow(HWND owner, POINT point) {
    ImeContext context(owner);
    if (context.handle() == nullptr) {
        return false;
    }

    COMPOSITIONFORM form{};
    form.dwStyle = CFS_POINT;
    form.ptCurrentPos = point;
    return ImmSetCompositionWindow(context.handle(), &form) != FALSE;
}

bool Win32ImeBackend::SetCandidateWindow(HWND owner, POINT point) {
    ImeContext context(owner);
    if (context.handle() == nullptr) {
        return false;
    }

    CANDIDATEFORM form{};
    form.dwIndex = 0;
    form.dwStyle = CFS_CANDIDATEPOS;
    form.ptCurrentPos = point;
    return ImmSetCandidateWindow(context.handle(), &form) != FALSE;
}

bool Win32ImeBackend::CancelComposition(HWND owner) noexcept {
    ImeContext context(owner);
    if (context.handle() == nullptr) {
        return false;
    }
    return ImmNotifyIME(
               context.handle(), NI_COMPOSITIONSTR, CPS_CANCEL, 0) != FALSE;
}

}  // namespace sutty
