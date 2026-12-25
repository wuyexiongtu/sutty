#pragma once

#include <cstddef>
#include <string>

namespace sutty::secure {

// P2-09b / AUD-68: best-effort zeroization of the whole retained string storage
// (including [size, capacity) bytes left behind by resize/shrink) before clear().
// This does not cover heap blocks freed by earlier std::string reallocations,
// OS paging, or crash dumps; callers must not treat it as a stronger guarantee.
void WipeBytes(void* data, std::size_t size) noexcept;
void WipeString(std::string& value) noexcept;
void WipeWideString(std::wstring& value) noexcept;

}  // namespace sutty::secure
