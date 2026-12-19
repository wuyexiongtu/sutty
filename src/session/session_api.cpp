// Compile-time checks for the public session surface.
// The worker implementation and factory live in session_worker.cpp.
#include "session_types.h"
#include "session_worker.h"

namespace {

static_assert(sutty::session::kMaxPendingFrames == 2,
              "mailbox contract changed");
static_assert(sutty::session::kInputQueueMaxCommands > 0,
              "input command capacity must be bounded and non-zero");
static_assert(sutty::session::kInputQueueMaxBytes > 0,
              "input byte capacity must be bounded and non-zero");

}  // namespace
