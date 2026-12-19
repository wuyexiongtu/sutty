#include "sutty/secure_wipe.h"

#include <windows.h>

namespace sutty::secure {

void WipeBytes(void* data, std::size_t size) noexcept
{
    if (data != nullptr && size != 0) {
        SecureZeroMemory(data, size);
    }
}

void WipeString(std::string& value) noexcept
{
    const std::size_t capacity = value.capacity();
    if (capacity > value.size()) {
        try {
            value.resize(capacity);
        } catch (...) {
        }
    }
    WipeBytes(value.data(), value.size());
    value.clear();
}

void WipeWideString(std::wstring& value) noexcept
{
    const std::size_t capacity = value.capacity();
    if (capacity > value.size()) {
        try {
            value.resize(capacity);
        } catch (...) {
        }
    }
    WipeBytes(value.data(), value.size() * sizeof(wchar_t));
    value.clear();
}

}  // namespace sutty::secure
