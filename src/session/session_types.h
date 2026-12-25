#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "session.h"
#include "terminal_types.h"

namespace sutty::session {

// P1-06b publication contract. The mailbox keeps at most two unconsumed
// frames; the worker pauses channel reads instead of overwriting a frame the
// UI has not taken yet.
inline constexpr std::size_t kMaxPendingFrames = 2;

// Bounded input queue limits. PostInput() never blocks and never writes a
// partial command; callers retain rejected bytes and retry.
inline constexpr std::size_t kInputQueueMaxCommands = 256;
inline constexpr std::size_t kInputQueueMaxBytes = 64u * 1024u;
// Bounded repeat count for one logical key action queued as a single command
// (for example moving the remote line-editor cursor across a wrapped line).
inline constexpr std::size_t kInputKeyRepeatMax = 4096;

// P2-06a-1: absolute live-session cap, not a tab-strip cap. Every tab that
// still owns a worker holds one slot, including starting, running, read-only,
// failed and closing tabs, until the tab is removed. Blank tabs do not count.
// The cap is 32 = 8 tabs x 4 panes per tab; tab creation itself remains capped
// at kMaxSessionTabs and per-tab layout at 4 panes.
inline constexpr std::size_t kMaxLiveSessions = 32;

// Target publication interval. The worker may publish initial/resize/final
// frames immediately; regular screen updates are coalesced to roughly 60 Hz.
inline constexpr std::uint32_t kPublishIntervalMs = 17;

// Maximum time the UI blocks in SessionWorker::CopyText(). The request itself
// is serviced on the worker thread; timeout returns kBusy without text.
inline constexpr std::uint32_t kCopyTextTimeoutMs = 100;

// P3-01c: the worker caps stored search matches at 1,000. total_matches and
// truncated in TextSearchResult still describe the full result set.
inline constexpr std::size_t kSearchMaxMatches = 1000;

// Remote command-history publication limits. The read-only exec query returns
// at most the last kRemoteHistoryMaxFetchLines history-file lines, and the
// worker never buffers more than kRemoteHistoryMaxBytes of stdout. Parsers keep
// at most kRemoteHistoryMaxEntries commands before merging with the current
// session's commands.
inline constexpr std::size_t kRemoteHistoryMaxBytes = 256u * 1024u;
inline constexpr std::size_t kRemoteHistoryMaxFetchLines = 2000u;
inline constexpr std::size_t kRemoteHistoryMaxEntries = 2000u;

// RC-02 remote directory prediction limits. Directory queries are debounced,
// time-bounded, cached for a short TTL and bounded in both output bytes and
// directory entries. Cache identity is (pane/session worker, generation,
// normalized directory key); at most kCdPredictionMaxCacheEntries keys are
// retained with least-recently-used eviction.
inline constexpr std::uint32_t kCdPredictionDebounceMs = 250;
inline constexpr std::uint32_t kCdPredictionTimeoutMs = 500;
// AUD-82: remote history exec used to fall back to the 3000 ms default while
// blocking the worker loop ahead of input/read; bound it explicitly.
inline constexpr std::uint32_t kRemoteHistoryQueryTimeoutMs = 1000;
inline constexpr std::uint32_t kCdPredictionCacheTtlMs = 3000;
inline constexpr std::size_t kCdPredictionMaxOutputBytes = 64u * 1024u;
inline constexpr std::size_t kCdPredictionMaxEntries = 200u;
inline constexpr std::size_t kCdPredictionMaxCacheEntries = 16u;

// RC-05 tmux compatibility probe. The read-only query runs through the
// independent exec channel at most once per pending request and accepts only
// one attached tmux client with a five-field single-line response. The
// interval, freshness and submit-delay values are consumed by the app layer;
// timeout and output bytes bound the worker-side exec.
inline constexpr std::uint32_t kTmuxProbeIntervalMs = 500;
inline constexpr std::uint32_t kTmuxProbeTimeoutMs = 1000;
inline constexpr std::uint32_t kTmuxProbeFreshMs = 1600;
inline constexpr std::uint32_t kTmuxSubmitProbeDelayMs = 200;
inline constexpr std::size_t kTmuxProbeMaxBytes = 8192u;

// First stderr/stdout line contract for the read-only history exec query:
//   sutty-history-v1:<bash|zsh|fish|unsupported>\n
// followed by the raw history file bytes (possibly empty). A valid header is
// required even when the file is missing; unsupported shells use
// "unsupported" and no payload. Any missing or malformed header is a failed
// query (ok=false), never a partial history list.
inline constexpr std::string_view kRemoteHistoryProtocolPrefix =
    "sutty-history-v1:";

// Matches ScreenModel's supported grid range. PostResize() rejects larger
// values before they reach the worker or SSH channel.
inline constexpr unsigned kMaxTerminalDimension = 10000;

enum class SessionState : std::uint8_t {
    kIdle = 0,
    kStarting,
    kRunning,
    // P2-07a-2: an established session lost its transport and is waiting for
    // the next bounded reconnect attempt. This is not a terminal state and
    // does not set end_reason.
    kReconnecting,
    // P2-07a-2: all automatic attempts were exhausted. The worker remains
    // alive, keeps the last frame/config in memory, and waits for manual
    // reconnect or stop. This is not a terminal state.
    kDisconnected,
    kStopping,
    kClosed,
    kFailed,
};

// P1-09a-1: why a session reached a terminal state. The worker writes this
// exactly once, together with kClosed/kFailed; non-terminal statuses keep
// kNone. kUserStop wins over any concurrent failure observed at exit.
enum class SessionEndReason : std::uint8_t {
    kNone = 0,
    kUserStop,
    kRemoteClosed,
    kTransportLost,
    kStartFailed,
    kTerminalFailed,
    kInternalFailure,
};

enum class SessionErrorCode : std::uint8_t {
    kNone = 0,
    kInvalidArgument,
    kNotInitialized,
    kQueueFull,
    kBusy,
    kSshFailure,
    kTerminalFailure,
    kAllocationFailure,
    kStopped,
    // P2-06a-1: the window already owns kMaxLiveSessions workers. This is an
    // application capacity decision, not a worker-busy state.
    kCapacity,
};

struct SessionError {
    SessionErrorCode code = SessionErrorCode::kNone;
    // Safe diagnostic text only. Never contains credentials, key material or
    // terminal/channel bytes. UI/diagnostics must not print it; user-facing
    // text is built from the structured fields below.
    std::wstring detail;
    // P1-09a-2: structured SSH failure metadata. Populated when a SessionError
    // wraps an ssh::SshError so BuildEndReasonText/BuildStartFailureText can
    // render a fixed stage phrase without reading detail.
    ssh::SshStage ssh_stage = ssh::SshStage::kNone;
    ssh::SshErrorSource ssh_source = ssh::SshErrorSource::kNone;
    ssh::SshFailureKind ssh_failure = ssh::SshFailureKind::kNone;
    int ssh_code = 0;
    // P2-05a-0: identifies whether the structured SSH failure came from the
    // target or the jump hop. Default target keeps existing UI text unchanged.
    ssh::SshConnectionRole ssh_role = ssh::SshConnectionRole::kTarget;
    // RC-04-3: chain position mirror of SshError. 0 means not part of a
    // multi-node chain; UI text renders location from these fields only.
    std::uint8_t ssh_jump_index = 0;
    std::uint8_t ssh_jump_count = 0;
    std::uint8_t ssh_proxy_index = 0;
    std::uint8_t ssh_proxy_count = 0;
    // P1-09b: structured terminal failure code. Kept separate from detail so
    // diagnostics can print a fixed ASCII name without touching user text.
    terminal::TerminalErrorCode terminal_code = terminal::TerminalErrorCode::kNone;

    bool ok() const noexcept { return code == SessionErrorCode::kNone; }
    void Clear() noexcept;
};

// P3-01c: worker search result. request_id is the value returned by
// PostSearch(); the UI must compare it with its current query before using the
// matches. error is non-empty when the worker could not search (for example an
// alternate-screen session or an allocation failure).
struct SearchResult {
    std::uint64_t request_id = 0;
    // R-08: global index of search.matches.front(); the UI combines it with the
    // local index to display and navigate beyond its 1,000-match page.
    std::size_t match_offset = 0;
    terminal::TextSearchResult search;
    SessionError error;
};

using SearchResultPtr = std::shared_ptr<const SearchResult>;

// P3-01c follow-up: asynchronous reveal outcome. PostRevealLine only queues;
// the worker publishes this result after it resolves the line against the
// current model. A failed result means the view must stay unchanged.
struct RevealResult {
    std::uint64_t request_id = 0;
    std::uint64_t line_id = 0;
    bool ok = false;
    int top_offset = 0;
    SessionError error;
};

// Remote history shell identified by the read-only exec query. kUnknown means
// the query failed or the protocol response was malformed; kUnsupported is a
// valid response for a shell other than bash/zsh/fish and carries no payload.
enum class RemoteHistoryShell : std::uint8_t {
    kUnknown = 0,
    kBash,
    kZsh,
    kFish,
    kUnsupported,
};

// Asynchronous result of PostRemoteHistoryRequest(). ok=true means the worker
// completed a valid protocol response, including an unsupported-shell or
// missing/empty history-file response; raw then holds at most
// kRemoteHistoryMaxBytes of file bytes after the header line. ok=false means
// the exec query failed (timeout, channel error, malformed response, stopped)
// and error is populated. A failed query is non-fatal to the terminal session
// and the UI silently keeps the current-session history.
struct RemoteHistoryResult {
    std::uint64_t request_id = 0;
    bool ok = false;
    // True when the result was capped by the fetch-line, byte or entry limits.
    bool truncated = false;
    RemoteHistoryShell shell = RemoteHistoryShell::kUnknown;
    // Raw file bytes after the protocol header line. Not guaranteed valid
    // UTF-8; the parser replaces malformed sequences.
    std::string raw;
    SessionError error;
};

// RC-02 remote directory query root. kCwd and kAbsolute carry an absolute
// UTF-8 directory path; kHome carries a normalized path relative to the remote
// $HOME (empty for the home directory itself).
enum class CdDirectoryQueryRoot : std::uint8_t {
    kCwd = 0,
    kHome,
    kAbsolute,
};

struct CdDirectoryQuery {
    CdDirectoryQueryRoot root = CdDirectoryQueryRoot::kCwd;
    std::string directory;
};

// Asynchronous result of PostCdDirectoryRequest(). ok=true means the read-only
// exec query completed with exit status 0 and raw holds at most
// kCdPredictionMaxOutputBytes of `ls -1p` stdout. The UI parses, filters,
// sorts and caps entries (kCdPredictionMaxEntries) from raw. ok=false means the
// query failed (timeout, channel error, non-zero exit status, stopped); error
// is populated and raw is empty. A failed query is non-fatal to the session
// and silently degrades cd prediction to the history-only popup.
struct CdDirectoryResult {
    std::uint64_t request_id = 0;
    bool ok = false;
    // True when stdout was capped by kCdPredictionMaxOutputBytes.
    bool truncated = false;
    std::string raw;
    SessionError error;
};

// RC-05 asynchronous result of PostTmuxStateRequest(). ok=true means the
// fixed read-only probe observed exactly one attached tmux client and parses
// its active pane state; client_count is then 1. ok=false is a fail-closed
// probe failure (exec error, non-zero status, empty/multi-client, truncation
// or malformed output) and is non-fatal to the interactive session. The app
// layer owns path normalization and the shell allowlist.
struct TmuxStateResult {
    std::uint64_t request_id = 0;
    bool ok = false;
    std::uint8_t client_count = 0;
    std::string pane_id;
    std::string pane_current_command;
    std::string pane_current_path;
    bool pane_in_mode = false;
    bool pane_dead = false;
    SessionError error;
};

const wchar_t* SessionStateName(SessionState state) noexcept;
const wchar_t* SessionErrorCodeName(SessionErrorCode code) noexcept;
// ASCII identifier used by diagnostics and tests (for example "remote-closed").
const wchar_t* SessionEndReasonName(SessionEndReason reason) noexcept;
// Maps synchronous Start() failures to the same terminal reasons the worker
// publishes, so main.cpp can build the same start-failure text.
SessionEndReason StartFailureReason(SessionErrorCode code) noexcept;

// Immutable value published from the worker to the UI. generation is assigned
// by the worker and only increases on a successful publication. damage is
// carried for later row-level rendering; P1-06b b-3 may still repaint all rows.
struct FrameSnapshot {
    std::uint64_t generation = 0;
    terminal::ScreenSnapshot screen;
    terminal::ScreenDamage damage;
    bool full_repaint = true;
    // Maximum accepted primary-screen top_offset for this frame. Always 0 on
    // the alternate screen or when no scrollback is retained.
    int scroll_max_offset = 0;
};

using FrameSnapshotPtr = std::shared_ptr<const FrameSnapshot>;

// UI-side generation/dimension gate. Accept() applies the D7 rule: only a
// strictly newer generation whose snapshot matches the current grid may be
// used. Reset() changes the expected grid but deliberately keeps the
// generation watermark, so frames from the old grid cannot become current
// again. A new session should create a new gate.
class SessionFrameGate final {
public:
    SessionFrameGate() = default;

    void Reset(unsigned columns, unsigned rows) noexcept;
    bool Accept(const FrameSnapshot& frame) noexcept;

    std::uint64_t last_generation() const noexcept {
        return last_generation_;
    }
    unsigned columns() const noexcept { return columns_; }
    unsigned rows() const noexcept { return rows_; }

private:
    std::uint64_t last_generation_ = 0;
    unsigned columns_ = 0;
    unsigned rows_ = 0;
};

// Point-in-time status for UI polling. The worker owns the authoritative state
// and must make this safe to call from the UI thread.
struct SessionStatus {
    SessionState state = SessionState::kIdle;
    SessionError error;
    std::uint64_t generation = 0;
    // Set only when state is kClosed/kFailed; kNone otherwise.
    SessionEndReason end_reason = SessionEndReason::kNone;
    // P2-07a-2: meaningful only in kReconnecting/kDisconnected.
    // attempt is the 1-based attempt currently in flight or the next attempt
    // being delayed; max_attempts is the frozen budget (5). next_delay_ms is
    // the scheduled wait before that attempt, 0 while an attempt is in flight
    // or after the budget is exhausted. All three stay 0 in every other state.
    std::uint8_t reconnect_attempt = 0;
    std::uint8_t reconnect_max_attempts = 0;
    std::uint32_t reconnect_next_delay_ms = 0;
    // AUD-14 follow-up: stale input (the model rejects it as kInvalidArgument,
    // e.g. a mouse cell outside a freshly shrunk grid) is dropped instead of
    // ending the session. This counter keeps the loss observable; it never
    // resets for the lifetime of the worker.
    std::uint64_t dropped_input_events = 0;
    // Last OSC 7 working directory reported by the remote shell, in UTF-8.
    // Empty when the shell has not reported one (or after a reconnect/reset).
    std::string current_directory;
};

// P1-09a-2: user-facing text derived only from end_reason/state/error.code and
// the structured SSH metadata. These functions never read error.detail.
// BuildEndReasonText returns an empty string for reasons that have no status
// text (kUserStop/kNone) or for non-terminal states.
std::wstring BuildEndReasonText(const SessionStatus& status, unsigned columns,
                                unsigned rows);
// Two-line dialog body: user phrase, then stage/source/code. Empty unless the
// status is a terminal kStartFailed.
std::wstring BuildStartFailureText(const SessionStatus& status);
// Deterministic allocation-failure seam for the start-failure modal test.
void FailNextStartFailureTextForTesting() noexcept;

}  // namespace sutty::session
