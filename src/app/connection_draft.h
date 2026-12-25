#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "session.h"

namespace sutty {

// RC-04-4: ordered connection chain nodes shown in the connection dialog.
// Consecutive proxy nodes form the ingress proxy chain of the following SSH
// node; proxies after the last jump belong to the target.
enum class ConnectionChainNodeKind : std::uint8_t {
    kProxy = 0,
    kJump,
};

struct ConnectionChainNode {
    ConnectionChainNode() = default;
    ~ConnectionChainNode() { ClearSecrets(); }
    ConnectionChainNode(const ConnectionChainNode&) = delete;
    ConnectionChainNode& operator=(const ConnectionChainNode&) = delete;
    ConnectionChainNode(ConnectionChainNode&& other) noexcept;
    ConnectionChainNode& operator=(ConnectionChainNode&& other) noexcept;

    ConnectionChainNodeKind kind = ConnectionChainNodeKind::kProxy;
    ssh::SshProxyConfig proxy;
    ssh::SshJumpHopConfig jump;

    // Zeroes secrets held by the active kind and wipes them in place.
    void ClearSecrets() noexcept;
};

// P2-02a-1: transient connection input owned by the connection dialog.
//
// This is deliberately not a persisted profile type: it has no file format,
// no serialization, and no global owner. A caller fills it in memory, moves it
// into BuildSshSessionConfig(), and the worker owns the resulting runtime
// config. Passwords and passphrases are zeroed on destruction.
enum class ConnectionDraftField : std::uint8_t {
    kNone = 0,
    kHost,
    kPort,
    kUser,
    kAuthMethod,
    kPrivateKey,
    kPassword,
    kChain,
    kProxyType,
    kProxyHost,
    kProxyPort,
    kProxyAuthMethod,
    kProxyUsername,
    kProxyPassword,
    kJumpHost,
    kJumpPort,
    kJumpUser,
    kJumpAuthMethod,
    kJumpPrivateKey,
    kJumpPassword,
};

struct ConnectionDraftError {
    ConnectionDraftField field = ConnectionDraftField::kNone;
    // Safe, user-facing text only. Never put a password or passphrase here.
    std::wstring message;
    // True when field belongs to draft.chain[chain_index].
    bool chain_node = false;
    std::size_t chain_index = 0;

    void Clear() noexcept {
        field = ConnectionDraftField::kNone;
        message.clear();
        chain_node = false;
        chain_index = 0;
    }
};

struct ConnectionDraft {
    ConnectionDraft() = default;
    ~ConnectionDraft();

    // A draft owns the only copy of the transient secrets. Keep it move-only so
    // a UI path cannot accidentally duplicate a password into a second owner.
    ConnectionDraft(const ConnectionDraft&) = delete;
    ConnectionDraft& operator=(const ConnectionDraft&) = delete;
    ConnectionDraft(ConnectionDraft&& other) noexcept;
    ConnectionDraft& operator=(ConnectionDraft&& other) noexcept;

    std::wstring host;
    std::uint16_t port = 22;
    std::wstring user;
    ssh::SshAuthMethod auth_method = ssh::SshAuthMethod::kPassword;
    std::wstring password;
    std::wstring private_key_path;
    std::wstring public_key_path;
    std::wstring passphrase;
    // Ordered local->target chain, excluding the fixed target at the end.
    std::vector<ConnectionChainNode> chain;

    // Zeroes target passwords, passphrases and every chain node secret in place
    // before clearing them. Safe to call more than once, including on a
    // moved-from draft.
    void ClearSecrets() noexcept;
};

// Parses a dialog port string as decimal 1..65535. Accepts surrounding ASCII
// whitespace. On failure the output port is left unchanged and error (when
// supplied) identifies kPort with a user-facing message.
bool ParseConnectionPort(const std::wstring& text, std::uint16_t* port,
                         ConnectionDraftError* error);

// Validates fields before the dialog closes. Does not touch the draft's
// secrets and does not perform any filesystem or registry access.
bool ValidateConnectionDraft(const ConnectionDraft& draft,
                             ConnectionDraftError* error);

// Builds the runtime SSH config from the draft. On success the draft's
// secrets are moved into config and the draft is cleared. On failure config is
// reset to a default, secret-free value and the draft is cleared.
bool BuildSshSessionConfig(ConnectionDraft draft, ssh::SshSessionConfig* config,
                           ConnectionDraftError* error);

// RC-06-6a: returns true when every SSH/proxy hop has the credential input
// needed to rebuild an equivalent connection directly from process memory.
// Does not inspect logs or persistence.
bool SshConfigHasReusableCredentials(
    const ssh::SshSessionConfig& config) noexcept;

// RC-06-6a: builds a dialog prefill containing target/chain topology and
// non-secret auth fields only. Secrets are deliberately never copied here;
// callers open the dialog so the user re-enters them when direct reuse is not
// possible or they cancel a fresh connection.
ConnectionDraft MakePrefillDraftFromSshConfig(
    const ssh::SshSessionConfig& config);

#ifdef SUTTY_D2D_TEST_HOOKS
void FailNextConnectionDraftValidationMessageForTesting() noexcept;
#endif

}  // namespace sutty