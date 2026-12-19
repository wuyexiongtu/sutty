#include "sutty/version.h"

#include <cstdio>
#include <cstring>

namespace {

bool expect_string(const char* actual, const char* expected, const char* label) {
    if (std::strcmp(actual, expected) == 0) {
        return true;
    }
    std::printf("FAIL %s: expected '%s', got '%s'\n", label, expected, actual);
    return false;
}

}  // namespace

int main() {
    bool ok = true;
    ok = expect_string(sutty::version_string(), SUTTY_VERSION_STRING, "version_string") && ok;
    ok = expect_string(sutty::kVersion, SUTTY_VERSION_STRING, "kVersion") && ok;
    ok = expect_string(sutty::kProductName, "sutty", "kProductName") && ok;

    if (!ok) {
        return 1;
    }

    std::printf("version_contract=ok version=%s\n", SUTTY_VERSION_STRING);
    return 0;
}
