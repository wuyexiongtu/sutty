#include "session_factory.h"

#include "libssh2_session.h"

namespace sutty::ssh {

std::unique_ptr<SshSession> CreateSshSession() {
    return std::make_unique<Libssh2Session>();
}

}  // namespace sutty::ssh
