#include "clipboard_win32.h"

#include <cstring>
#include <cwchar>
#include <limits>

namespace sutty {
namespace {

constexpr int kClipboardOpenAttempts = 4;
constexpr DWORD kClipboardRetryDelayMs = 10;

void ClearError(std::wstring* error) noexcept {
    if (error != nullptr) {
        error->clear();
    }
}

void SetError(std::wstring* error, const wchar_t* message) noexcept {
    if (error != nullptr) {
        try {
            error->assign(message);
        } catch (...) {
            error->clear();
        }
    }
}

bool Fail(std::wstring* error, const wchar_t* message) noexcept {
    SetError(error, message);
    return false;
}

ClipboardReadResult FailRead(std::wstring* error,
                             const wchar_t* message) noexcept {
    SetError(error, message);
    return ClipboardReadResult::kUnavailable;
}

class ClipboardGuard final {
public:
    explicit ClipboardGuard(HWND owner) noexcept {
        for (int attempt = 0; attempt < kClipboardOpenAttempts; ++attempt) {
            if (OpenClipboard(owner) != FALSE) {
                opened_ = true;
                return;
            }
            if (attempt + 1 < kClipboardOpenAttempts) {
                Sleep(kClipboardRetryDelayMs);
            }
        }
    }

    ~ClipboardGuard() {
        if (opened_) {
            CloseClipboard();
        }
    }

    ClipboardGuard(const ClipboardGuard&) = delete;
    ClipboardGuard& operator=(const ClipboardGuard&) = delete;

    bool opened() const noexcept { return opened_; }

private:
    bool opened_ = false;
};

class GlobalLockGuard final {
public:
    explicit GlobalLockGuard(HANDLE handle) noexcept
        : handle_(handle), data_(GlobalLock(handle)) {}

    ~GlobalLockGuard() {
        if (data_ != nullptr) {
            GlobalUnlock(handle_);
        }
    }

    GlobalLockGuard(const GlobalLockGuard&) = delete;
    GlobalLockGuard& operator=(const GlobalLockGuard&) = delete;

    void* data() const noexcept { return data_; }

private:
    HANDLE handle_ = nullptr;
    void* data_ = nullptr;
};

ClipboardReadResult ReadTextFromHandle(HANDLE handle, std::size_t max_chars,
                                       std::wstring* text,
                                       std::wstring* error) {
    ClearError(error);
    if (text == nullptr) {
        return FailRead(error, L"clipboard text output missing");
    }
    text->clear();
    if (handle == nullptr) {
        return FailRead(error, L"clipboard text unavailable");
    }

    const SIZE_T bytes = GlobalSize(handle);
    if (bytes == 0 || bytes % sizeof(wchar_t) != 0) {
        return FailRead(error, L"clipboard text invalid");
    }

    GlobalLockGuard locked(handle);
    if (locked.data() == nullptr) {
        return FailRead(error, L"clipboard text lock failed");
    }

    const auto* chars = static_cast<const wchar_t*>(locked.data());
    const std::size_t units = bytes / sizeof(wchar_t);
    std::size_t scan_units = units;
    if (max_chars < units) {
        scan_units = max_chars == (std::numeric_limits<std::size_t>::max)()
                         ? units
                         : max_chars + 1;
    }

    const wchar_t* end = std::wmemchr(chars, L'\0', scan_units);
    if (end == nullptr) {
        if (max_chars < units) {
            SetError(error, L"clipboard text too large");
            return ClipboardReadResult::kTooLarge;
        }
        return FailRead(error, L"clipboard text has no terminator");
    }

    try {
        text->assign(chars, static_cast<std::size_t>(end - chars));
    } catch (...) {
        text->clear();
        return FailRead(error, L"clipboard allocation failed");
    }
    return ClipboardReadResult::kOk;
}

}  // namespace

ClipboardReadResult Win32Clipboard::ReadText(HWND owner, std::wstring* text,
                                             std::wstring* error,
                                             std::size_t max_chars) {
    ClearError(error);
    if (text == nullptr) {
        return FailRead(error, L"clipboard text output missing");
    }
    text->clear();

    if (IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
        return FailRead(error, L"clipboard text unavailable");
    }

    ClipboardGuard clipboard(owner);
    if (!clipboard.opened()) {
        return FailRead(error, L"clipboard unavailable");
    }

    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        return FailRead(error, L"clipboard text unavailable");
    }

    return ReadTextFromHandle(handle, max_chars, text, error);
}

#ifdef SUTTY_D2D_TEST_HOOKS
ClipboardReadResult Win32Clipboard::ReadTextFromGlobalForTesting(
    HANDLE handle, std::size_t max_chars, std::wstring* text,
    std::wstring* error) {
    return ReadTextFromHandle(handle, max_chars, text, error);
}
#endif

bool Win32Clipboard::WriteText(HWND owner, std::wstring_view text,
                               std::wstring* error) {
    ClearError(error);
    if (text.find(L'\0') != std::wstring_view::npos) {
        return Fail(error, L"clipboard text contains NUL");
    }
    if (text.size() == (std::numeric_limits<std::size_t>::max)()) {
        return Fail(error, L"clipboard text too large");
    }

    const std::size_t chars = text.size() + 1;
    if (chars > (std::numeric_limits<std::size_t>::max)() /
                    sizeof(wchar_t)) {
        return Fail(error, L"clipboard text too large");
    }

    const SIZE_T bytes =
        static_cast<SIZE_T>(chars * sizeof(wchar_t));
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory == nullptr) {
        return Fail(error, L"clipboard allocation failed");
    }

    {
        GlobalLockGuard locked(memory);
        if (locked.data() == nullptr) {
            GlobalFree(memory);
            return Fail(error, L"clipboard text lock failed");
        }

        auto* destination = static_cast<wchar_t*>(locked.data());
        if (!text.empty()) {
            std::memcpy(destination, text.data(),
                        text.size() * sizeof(wchar_t));
        }
        destination[text.size()] = L'\0';
    }

    ClipboardGuard clipboard(owner);
    if (!clipboard.opened()) {
        GlobalFree(memory);
        return Fail(error, L"clipboard unavailable");
    }
    if (EmptyClipboard() == FALSE) {
        GlobalFree(memory);
        return Fail(error, L"clipboard empty failed");
    }
    if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        GlobalFree(memory);
        return Fail(error, L"clipboard write failed");
    }

    // SetClipboardData owns the movable global memory after success.
    return true;
}

}  // namespace sutty
