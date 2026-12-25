// Compile gate for the P1-06b public session surface. b-0 intentionally has no
// runtime behavior here; b-1 supplies SessionWorker and the factory.
#include "session_types.h"
#include "session_worker.h"

namespace {

static_assert(sutty::session::kMaxPendingFrames == 2,
              "P1-06b mailbox contract changed without a plan revision");
static_assert(sutty::session::kInputQueueMaxCommands > 0,
              "input command capacity must be bounded and non-zero");
static_assert(sutty::session::kInputQueueMaxBytes > 0,
              "input byte capacity must be bounded and non-zero");

}  // namespace
