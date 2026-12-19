#include "win_file.h"

#include <algorithm>
#include <string>

namespace sutty::ssh {
namespace {

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

void SetWin32Error(DWORD* error, DWORD value) noexcept {
    if (error != nullptr) {
        *error = value;
    }
}

void ClearSensitive(std::string* value) noexcept {
    if (value == nullptr) {
        return;
    }
    if (!value->empty()) {
        SecureZeroMemory(value->data(), value->size());
    }
    value->clear();
}

}  // namespace

bool ReadWidePathFile(const std::wstring& path, std::size_t max_bytes,
                      std::string* bytes, DWORD* win32_error,
                      ReadProgressObserver observer, void* observer_context) {
    if (bytes == nullptr) {
        SetWin32Error(win32_error, ERROR_INVALID_PARAMETER);
        return false;
    }
    ClearSensitive(bytes);
    SetWin32Error(win32_error, ERROR_SUCCESS);

    HANDLE raw = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        SetWin32Error(win32_error, GetLastError());
        return false;
    }
    ScopedHandle file(raw);

    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(file.get(), &file_size)) {
        SetWin32Error(win32_error, GetLastError());
        return false;
    }
    if (file_size.QuadPart < 0 ||
        file_size.QuadPart > static_cast<LONGLONG>(max_bytes)) {
        SetWin32Error(win32_error, ERROR_FILE_TOO_LARGE);
        return false;
    }

    const std::size_t size = static_cast<std::size_t>(file_size.QuadPart);
    std::string data;
    try {
        data.resize(size);
    } catch (...) {
        SetWin32Error(win32_error, ERROR_OUTOFMEMORY);
        return false;
    }

    std::size_t offset = 0;
    while (offset < size) {
        const std::size_t remaining = size - offset;
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(remaining, 64u * 1024u));
        DWORD read = 0;
        if (!ReadFile(file.get(), data.data() + offset, chunk, &read, nullptr)) {
            const DWORD error = GetLastError();
            ClearSensitive(&data);
            SetWin32Error(win32_error, error);
            return false;
        }
        if (read == 0) {
            ClearSensitive(&data);
            SetWin32Error(win32_error, ERROR_HANDLE_EOF);
            return false;
        }
        offset += static_cast<std::size_t>(read);
        if (observer != nullptr) {
            observer(observer_context);
        }
    }

    // The file is opened with FILE_SHARE_WRITE for compatibility with editors
    // that keep keys open. A writer can therefore append while we read; the
    // initial size is no longer a complete-file contract. Re-check the size
    // before publishing the buffer so a partial snapshot is never returned.
    LARGE_INTEGER final_size{};
    if (!GetFileSizeEx(file.get(), &final_size)) {
        const DWORD error = GetLastError();
        ClearSensitive(&data);
        SetWin32Error(win32_error, error);
        return false;
    }
    if (final_size.QuadPart != file_size.QuadPart) {
        ClearSensitive(&data);
        SetWin32Error(win32_error, ERROR_FILE_INVALID);
        return false;
    }

    bytes->swap(data);
    return true;
}

}  // namespace sutty::ssh
