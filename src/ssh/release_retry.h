#pragma once

namespace sutty::ssh::detail {

using ReleaseCall = int (*)(void*);

struct ReleaseAttempt {
    int attempts = 0;
    bool released = false;
    int last_error = 0;
};

// R-03: libssh2 channel/session frees can return LIBSSH2_ERROR_EAGAIN while
// the resource is still owned by libssh2. Callers must keep the pointer until
// a zero return; this helper makes that bounded retry policy testable without
// a real socket or a live libssh2 session.
inline ReleaseAttempt RetryRelease(void* resource,
                                   ReleaseCall release,
                                   int max_attempts) noexcept {
    ReleaseAttempt result;
    if (resource == nullptr || release == nullptr || max_attempts <= 0) {
        return result;
    }
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        ++result.attempts;
        result.last_error = release(resource);
        if (result.last_error == 0) {
            result.released = true;
            return result;
        }
    }
    return result;
}

}  // namespace sutty::ssh::detail
