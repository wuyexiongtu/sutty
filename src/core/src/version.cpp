#include "sutty/version.h"

static_assert(__cplusplus >= 201703L, "sutty requires C++17 or later");

namespace sutty {

const char* version_string() noexcept {
    return kVersion;
}

}  // namespace sutty
