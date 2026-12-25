// R-03: libssh2 release calls return LIBSSH2_ERROR_EAGAIN while ownership is
// still retained. This test exercises the bounded retry policy used by the
// transport and jump bridge without opening a socket.
#include "release_retry.h"

#include <cstdint>
#include <cstdio>

namespace {

using sutty::ssh::detail::ReleaseAttempt;
using sutty::ssh::detail::RetryRelease;

constexpr int kSuccess = 0;
constexpr int kEagain = -37;
constexpr int kFailure = -1;

struct FakeRelease {
    int calls = 0;
    int eagain_count = 0;
    int final_result = kSuccess;
};

int FakeFree(void* context) {
    auto* fake = static_cast<FakeRelease*>(context);
    ++fake->calls;
    if (fake->calls <= fake->eagain_count) {
        return kEagain;
    }
    return fake->final_result;
}

bool CheckAttempt(const char* label, const ReleaseAttempt& actual,
                  int attempts, bool released, int last_error) {
    if (actual.attempts == attempts && actual.released == released &&
        actual.last_error == last_error) {
        return true;
    }
    std::printf(
        "FAIL %s attempts=%d released=%d last_error=%d expected=%d/%d/%d\n",
        label, actual.attempts, actual.released ? 1 : 0, actual.last_error,
        attempts, released ? 1 : 0, last_error);
    return false;
}

bool TestImmediateRelease() {
    FakeRelease fake;
    const ReleaseAttempt result = RetryRelease(&fake, FakeFree, 3);
    return CheckAttempt("immediate", result, 1, true, kSuccess) &&
           fake.calls == 1;
}

bool TestEagainThenRelease() {
    FakeRelease fake;
    fake.eagain_count = 1;
    const ReleaseAttempt result = RetryRelease(&fake, FakeFree, 3);
    return CheckAttempt("retry", result, 2, true, kSuccess) &&
           fake.calls == 2;
}

bool TestPersistentEagainIsExhausted() {
    FakeRelease fake;
    fake.eagain_count = 100;
    const ReleaseAttempt result = RetryRelease(&fake, FakeFree, 3);
    return CheckAttempt("exhausted", result, 3, false, kEagain) &&
           fake.calls == 3;
}

bool TestNullAndInvalidArgument() {
    int resource = 0;
    const ReleaseAttempt null_resource = RetryRelease(nullptr, FakeFree, 3);
    const ReleaseAttempt null_callable = RetryRelease(&resource, nullptr, 3);
    const ReleaseAttempt zero_attempts = RetryRelease(&resource, FakeFree, 0);
    return CheckAttempt("null_resource", null_resource, 0, false, 0) &&
           CheckAttempt("null_callable", null_callable, 0, false, 0) &&
           CheckAttempt("zero_attempts", zero_attempts, 0, false, 0);
}

bool TestHardFailureDoesNotClaimRelease() {
    FakeRelease fake;
    fake.final_result = kFailure;
    const ReleaseAttempt result = RetryRelease(&fake, FakeFree, 3);
    return CheckAttempt("hard_failure", result, 3, false, kFailure) &&
           fake.calls == 3;
}

}  // namespace

int main() {
    const bool immediate = TestImmediateRelease();
    const bool retry = TestEagainThenRelease();
    const bool exhausted = TestPersistentEagainIsExhausted();
    const bool invalid = TestNullAndInvalidArgument();
    const bool hard_failure = TestHardFailureDoesNotClaimRelease();
    const bool passed =
        immediate && retry && exhausted && invalid && hard_failure;
    std::printf(
        "ssh_release_retry immediate=%d retry=%d exhausted=%d invalid=%d "
        "hard_failure=%d exit=%d\n",
        immediate ? 1 : 0, retry ? 1 : 0, exhausted ? 1 : 0,
        invalid ? 1 : 0, hard_failure ? 1 : 0, passed ? 0 : 1);
    return passed ? 0 : 1;
}
