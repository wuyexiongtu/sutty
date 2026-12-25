#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "session_types.h"

namespace sutty::ssh {
struct SshSessionConfig;
}

namespace sutty::session {

enum class SessionNotification : std::uint8_t {
    kFrameReady = 0,
    kStateChanged,
    // P3-01c: a new SearchResult is waiting in TakeSearchResult().
    kSearchReady,
    // A RevealResult is waiting in TakeRevealResult().
    kRevealReady,
    // A RemoteHistoryResult is waiting in TakeRemoteHistoryResult().
    kHistoryReady,
    // RC-02: a CdDirectoryResult is waiting in TakeCdDirectoryResult().
    kCdDirectoryReady,
    // RC-05: a TmuxStateResult is waiting in TakeTmuxStateResult().
    kTmuxStateReady,
};

// UI-side callback. Implementations run on the worker thread and must only
// wake the UI (for example, PostMessage); they must not draw, block or call
// back into the worker.
class SessionObserver {
public:
    virtual ~SessionObserver() = default;
    // Returns true when the wake-up was actually delivered. A false result
    // must leave the worker free to notify the next publish instead of
    // suppressing all later wake-ups behind a stale pending flag.
    virtual bool OnSessionNotification(SessionNotification notification) noexcept = 0;
};

// Single-session worker contract. b-0 freezes the public surface; b-1 provides
// the concrete implementation and factory. The worker owns the SSH session and
// ScreenModel for its entire lifetime.
class SessionWorker {
public:
    virtual ~SessionWorker() = default;

    // Launches the worker exactly once and returns true as soon as the thread
    // is running. Connection/authentication/shell failures are reported later
    // through status() and kStateChanged; they are not synchronous Start
    // failures. Invalid configuration or thread/allocation failure returns
    // false and leaves the worker in kFailed without a running thread.
    virtual bool Start(SessionError* error = nullptr) = 0;

    // Idempotent asynchronous stop. Safe from any state; does not wait for the
    // worker thread to exit.
    virtual void RequestStop() noexcept = 0;

    // P2-07d: asks an exhausted worker in kDisconnected to start a fresh
    // five-attempt budget immediately, without the first 1s backoff. The same
    // worker, tab and in-memory config are reused. Any other state, including
    // kRunning/kReconnecting, returns false with kBusy. Defaults to unsupported
    // so lightweight test doubles remain source-compatible.
    virtual bool RequestReconnect(SessionError* error = nullptr) noexcept {
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kBusy;
            error->detail = L"manual reconnect is not supported";
        }
        return false;
    }

    // P2-06a-2 seam: selects whether this worker publishes periodic snapshots
    // to the UI. Default is active. a-2 records the request only; b-1 applies
    // the transport/read and forced-full-frame behavior.
    virtual void SetPresentationActive(bool active) noexcept = 0;

    // Polls or waits for kClosed/kFailed. timeout_ms=0 is a poll. Returns true
    // only when the worker has reached a terminal state.
    virtual bool WaitForStopped(unsigned timeout_ms) = 0;

    // Copies bytes into the bounded input queue. All-or-error: a false result
    // writes no partial command and leaves queued commands unchanged. The
    // caller must retain rejected bytes and retry or surface an error.
    virtual bool PostInput(std::string_view utf8,
                           SessionError* error = nullptr) = 0;

    // Queues one non-text key event. The worker encodes it against the live
    // ScreenModel so application cursor/keypad modes and modifiers are applied
    // on the worker thread. A false result queues nothing.
    virtual bool PostKey(const terminal::KeyEvent& key,
                         SessionError* error = nullptr) = 0;

    // Queues one key event repeated count times as a single logical input
    // command, preserving live key encoding on the worker thread. Empty repeat
    // is a no-op; count above kInputKeyRepeatMax or a queue failure returns
    // false and queues nothing. Defaults to looping PostKey for test doubles.
    virtual bool PostKeyRepeated(const terminal::KeyEvent& key,
                                 std::size_t count,
                                 SessionError* error = nullptr) {
        if (count == 0) {
            if (error != nullptr) {
                error->Clear();
            }
            return true;
        }
        if (count > kInputKeyRepeatMax) {
            if (error != nullptr) {
                error->Clear();
                error->code = SessionErrorCode::kInvalidArgument;
                error->detail = L"key repeat count is out of range";
            }
            return false;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (!PostKey(key, error)) {
                return false;
            }
        }
        return true;
    }

    // Queues one mouse action. The worker encodes it against the live mouse
    // mode and protocol; the UI only supplies cell coordinates and modifiers.
    // A false result queues nothing.
    virtual bool PostMouse(const terminal::MouseEvent& mouse,
                           SessionError* error = nullptr) = 0;

    // Latest-wins resize request. columns and rows are in terminal cells.
    virtual bool PostResize(unsigned columns, unsigned rows,
                            SessionError* error = nullptr) = 0;

    // Latest-wins primary-screen scroll request. top_offset=0 follows the live
    // bottom; positive values request history from the bottom. The worker
    // clamps the request to the retained scrollback and reports the actual
    // offset in FrameSnapshot::screen.scroll_offset. Negative values are
    // rejected with kInvalidArgument; stopping/stopped workers return kStopped.
    virtual bool PostScroll(int top_offset, SessionError* error = nullptr) = 0;

    // Copies a primary-screen text range on the worker thread. Blocks for at
    // most kCopyTextTimeoutMs; timeout returns kBusy without text. A stopping
    // or stopped worker returns kStopped. On failure utf8 is empty; on success
    // it contains UTF-8 with '\n' line separators.
    virtual bool CopyText(const terminal::TextRange& range, std::string* utf8,
                          SessionError* error = nullptr) = 0;

    // P3-01c/R-08: copies query into a latest-wins worker request. request_id is
    // assigned before return on success and set to 0 on failure. match_offset
    // selects the first global hit, allowing the UI to page past its 1,000
    // match cache without changing the query. The worker publishes at most one
    // SearchResult; an older query or older result is discarded. Empty or
    // overlong queries return kInvalidArgument; stopping workers return
    // kStopped. Defaults to unsupported for test doubles.
    virtual bool PostSearch(std::wstring_view query, std::uint64_t* request_id,
                            SessionError* error = nullptr) {
        (void)query;
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
            error->detail = L"search is not supported";
        }
        return false;
    }
    virtual bool PostSearch(std::wstring_view query, std::size_t match_offset,
                            std::uint64_t* request_id,
                            SessionError* error = nullptr) {
        (void)match_offset;
        return PostSearch(query, request_id, error);
    }
    // Same latest-wins search request with explicit case matching. Test doubles
    // that only implement the legacy overloads inherit this bridge.
    virtual bool PostSearch(std::wstring_view query, std::size_t match_offset,
                            bool match_case, std::uint64_t* request_id,
                            SessionError* error = nullptr) {
        (void)match_case;
        return PostSearch(query, match_offset, request_id, error);
    }

    // Takes the newest search result and clears the slot. nullptr means no
    // unconsumed result. Safe to call from the UI thread.
    virtual SearchResultPtr TakeSearchResult() noexcept { return nullptr; }

    // R-06: when the worker cannot allocate the SearchResult, it publishes a
    // failure id through this slot instead of retrying forever. Returns false
    // when no unconsumed failure is pending.
    virtual bool TakeSearchFailure(std::uint64_t* request_id) noexcept {
        (void)request_id;
        return false;
    }

    // P3-01c: requests that the primary view reveal line_id, placing it
    // margin_rows below the top when possible. The worker computes and clamps
    // the offset, then publishes a frame. Requests are latest-wins.
    // line_id=0 is invalid; stopping workers return kStopped. request_id is
    // assigned on success and must be used to filter TakeRevealResult(). A
    // queued line can still be evicted before processing; that outcome is
    // delivered asynchronously via kRevealReady instead of being silent.
    virtual bool PostRevealLine(std::uint64_t line_id, unsigned margin_rows,
                                SessionError* error = nullptr,
                                std::uint64_t* request_id = nullptr) {
        (void)line_id;
        (void)margin_rows;
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
            error->detail = L"reveal is not supported";
        }
        return false;
    }

    // Takes the newest reveal result and clears the slot. Returns false when
    // no result is pending. Safe to call from the UI thread. The result is
    // moved into out to avoid a second allocation in the worker.
    virtual bool TakeRevealResult(RevealResult* out) noexcept {
        (void)out;
        return false;
    }

    // Queues a latest-wins asynchronous request to read the remote shell's
    // command-history file through a read-only exec channel. Only kRunning
    // accepts the request; starting/reconnecting/disconnected return kBusy,
    // stopping/closed/failed return kStopped, idle returns kNotInitialized,
    // and a null request_id returns kInvalidArgument. On success request_id is
    // assigned and the result is later published through kHistoryReady and
    // TakeRemoteHistoryResult(). The request never touches the interactive
    // shell's input, and failures are non-fatal to the session. Defaults to
    // unsupported so lightweight test doubles remain source-compatible.
    virtual bool PostRemoteHistoryRequest(std::uint64_t* request_id,
                                          SessionError* error = nullptr) {
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
            error->detail = L"remote history is not supported";
        }
        return false;
    }

    // Takes the newest remote history result and clears the slot. Returns
    // false when no result is pending. Safe to call from the UI thread. The
    // result is moved into out to avoid a second allocation in the worker.
    virtual bool TakeRemoteHistoryResult(RemoteHistoryResult* out) noexcept {
        (void)out;
        return false;
    }

    // RC-02: queues a latest-wins read-only directory listing request on its
    // own request slot, separate from PostRemoteHistoryRequest(). Only
    // kRunning accepts the request; starting/reconnecting/disconnected return
    // kBusy, stopping/closed/failed return kStopped, idle returns
    // kNotInitialized, and a null request_id or invalid query returns
    // kInvalidArgument. The request is debounced by kCdPredictionDebounceMs
    // after the newest post, executes with kCdPredictionTimeoutMs, and serves
    // fresh successful results from a per-worker LRU cache for
    // kCdPredictionCacheTtlMs. On success request_id is assigned and the result
    // is later published through kCdDirectoryReady and
    // TakeCdDirectoryResult(). Failures are non-fatal and never write to the
    // interactive shell. Defaults to unsupported so test doubles stay
    // source-compatible.
    virtual bool PostCdDirectoryRequest(const CdDirectoryQuery& query,
                                        std::uint64_t* request_id,
                                        SessionError* error = nullptr) {
        (void)query;
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
            error->detail = L"cd directory prediction is not supported";
        }
        return false;
    }

    // Takes the newest cd directory result and clears the slot. Returns false
    // when no result is pending. Safe to call from the UI thread.
    virtual bool TakeCdDirectoryResult(CdDirectoryResult* out) noexcept {
        (void)out;
        return false;
    }

    // RC-05: queues a latest-wins read-only tmux state probe on its own slot,
    // separate from remote history and cd directory requests. Only kRunning
    // accepts the request; starting/reconnecting/disconnected return kBusy,
    // stopping/closed/failed return kStopped, idle returns kNotInitialized,
    // and a null request_id returns kInvalidArgument. On success request_id is
    // assigned and the result is later published through kTmuxStateReady and
    // TakeTmuxStateResult(). The probe yields to pending history/cd queries,
    // uses kTmuxProbeTimeoutMs and kTmuxProbeMaxBytes, never touches the
    // interactive shell, and failures are non-fatal. Defaults to unsupported
    // so lightweight test doubles remain source-compatible.
    virtual bool PostTmuxStateRequest(std::uint64_t* request_id,
                                      SessionError* error = nullptr) {
        if (request_id != nullptr) {
            *request_id = 0;
        }
        if (error != nullptr) {
            error->Clear();
            error->code = SessionErrorCode::kStopped;
            error->detail = L"tmux state probe is not supported";
        }
        return false;
    }

    // Takes the newest tmux state result and clears the slot. Returns false
    // when no result is pending. Safe to call from the UI thread.
    virtual bool TakeTmuxStateResult(TmuxStateResult* out) noexcept {
        (void)out;
        return false;
    }

    // Returns the newest published frame and drops older unconsumed frames.
    // Returns nullptr when no frame has been published or all frames were
    // already taken. Safe to call from the UI thread.
    virtual FrameSnapshotPtr TakeLatestFrame() noexcept = 0;

    // Latest DEC mode 2004 state parsed by the worker's terminal model.
    // Updated as soon as output is fed, before the corresponding snapshot is
    // drained by the UI; safe to call from the UI thread. Defaults to false
    // so lightweight test doubles remain source-compatible.
    virtual bool bracketed_paste() const noexcept { return false; }

    // RC-06-6a: copies the connection topology and any credentials still
    // retained for reconnect into *out. The caller owns and must clear *out.
    // Returns false when the worker has no retained connection description
    // (lightweight test doubles also inherit this default). Never logs or
    // exposes secrets; callers stay in process memory only.
    virtual bool CopyConnectionConfig(ssh::SshSessionConfig* out) const noexcept {
        (void)out;
        return false;
    }

    // Thread-safe point-in-time status. The returned detail text never contains
    // credentials or terminal bytes.
    virtual SessionStatus status() const = 0;
};

// b-0 declares the factory for the frozen contract; b-1 provides the
// implementation. The returned worker owns config (including secrets); the
// observer must remain valid until the worker reaches kClosed/kFailed.
std::unique_ptr<SessionWorker> CreateSessionWorker(
    ssh::SshSessionConfig config,
    SessionObserver* observer);

}  // namespace sutty::session
