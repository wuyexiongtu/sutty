#include "sutty/secure_wipe.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

bool Check(bool condition, const char* label)
{
    if (!condition) {
        std::printf("FAIL %s\n", label);
    }
    return condition;
}

}  // namespace

int main()
{
    bool bytes_ok = true;
    char bytes[8] = {'p', 'a', 's', 's', 'w', 'o', 'r', 'd'};
    sutty::secure::WipeBytes(bytes, sizeof(bytes));
    for (char byte : bytes) {
        bytes_ok &= Check(byte == '\0', "wipe.bytes");
    }
    sutty::secure::WipeBytes(nullptr, 0);
    sutty::secure::WipeBytes(nullptr, 8);

    bool string_ok = true;
    std::string text = "P2-09-CANARY";
    sutty::secure::WipeString(text);
    string_ok &= Check(text.empty(), "wipe.string");

    bool wide_ok = true;
    std::wstring wide = L"P2-09-CANARY";
    sutty::secure::WipeWideString(wide);
    wide_ok &= Check(wide.empty(), "wipe.wide");

    std::string long_text(64, 'x');
    sutty::secure::WipeString(long_text);
    string_ok &= Check(long_text.empty(), "wipe.long-string");

    // AUD-68: shrinking a string leaves the old bytes in [size, capacity);
    // WipeString must zero the whole retained storage, not only size().
    std::string shrunk(64, 'S');
    shrunk.resize(8);
    const std::size_t shrunk_capacity = shrunk.capacity();
    const char* shrunk_buffer = shrunk.data();
    sutty::secure::WipeString(shrunk);
    bool capacity_clean = shrunk.empty();
    for (std::size_t i = 0; i < shrunk_capacity; ++i) {
        capacity_clean &= shrunk_buffer[i] == '\0';
    }
    string_ok &= Check(capacity_clean, "wipe.string.capacity");

    sutty::secure::WipeString(text);
    string_ok &= Check(text.empty(), "wipe.idempotent");

    std::wstring wide_shrunk(32, L'W');
    wide_shrunk.resize(4);
    const std::size_t wide_capacity = wide_shrunk.capacity();
    const wchar_t* wide_buffer = wide_shrunk.data();
    sutty::secure::WipeWideString(wide_shrunk);
    bool wide_capacity_clean = wide_shrunk.empty();
    for (std::size_t i = 0; i < wide_capacity; ++i) {
        wide_capacity_clean &= wide_buffer[i] == L'\0';
    }
    wide_ok &= Check(wide_capacity_clean, "wipe.wide.capacity");

    const bool ok = bytes_ok && string_ok && wide_ok;
    std::printf("secure_wipe bytes=%d string=%d wide=%d exit=%d\n",
                bytes_ok ? 1 : 0, string_ok ? 1 : 0, wide_ok ? 1 : 0,
                ok ? 0 : 1);
    return ok ? 0 : 1;
}
