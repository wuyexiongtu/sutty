#include "session_worker.h"
#include "session_worker_internal.h"
#include "terminal_types.h"
#include "tmux_probe.h"
#include "sutty/diagnostics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using sutty::session::CdDirectoryQuery;
using sutty::session::CdDirectoryQueryRoot;
using sutty::session::CdDirectoryResult;
using sutty::session::FrameSnapshot;
using sutty::session::FrameSnapshotPtr;
using sutty::session::RemoteHistoryResult;
using sutty::session::RemoteHistoryShell;
using sutty::session::SearchResult;
using sutty::session::SearchResultPtr;
using sutty::session::RevealResult;
using sutty::session::SessionError;
using sutty::session::SessionErrorCode;
using sutty::session::SessionEndReason;
using sutty::session::SessionNotification;
using sutty::session::SessionObserver;
using sutty::session::SessionState;
using sutty::session::SessionStatus;
using sutty::session::SessionWorker;
using sutty::session::TmuxStateResult;
using sutty::session::detail::SessionWorkerTestHooks;
using sutty::terminal::Cell;
using sutty::terminal::ScreenSnapshot;
using sutty::terminal::TextRange;
using sutty::terminal::TerminalErrorCode;

constexpr unsigned kWaitMs = 3000;

bool CheckBool(const char* label, bool actual, bool expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

bool CheckCode(const char* label, SessionErrorCode actual,
               SessionErrorCode expected)
{
    return CheckInt(label, static_cast<int>(actual), static_cast<int>(expected));
}

bool CheckReason(const char* label, SessionEndReason actual,
                 SessionEndReason expected)
{
    return CheckInt(label, static_cast<int>(actual), static_cast<int>(expected));
}

bool CheckWString(const char* label, const wchar_t* actual,
                  const wchar_t* expected)
{
    if (std::wcscmp(actual, expected) == 0) {
        return true;
    }
    std::printf("FAIL %s actual=%ls expected=%ls\n", label, actual, expected);
    return false;
}

bool CheckString(const char* label, const std::string& actual,
                 const std::string& expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual-size=%llu expected-size=%llu actual=\"%s\" "
                "expected=\"%s\"\n",
                label, static_cast<unsigned long long>(actual.size()),
                static_cast<unsigned long long>(expected.size()),
                actual.c_str(), expected.c_str());
    return false;
}

#if defined(SUTTY_DIAGNOSTICS)
std::mutex g_diag_mutex;
std::vector<std::string> g_diag_lines;

void CaptureDiagnostics(void*, const char* line, std::size_t length)
{
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    g_diag_lines.emplace_back(line, length);
}

void BeginDiagnosticsCapture()
{
    sutty::diagnostics::ResetForTesting();
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        g_diag_lines.clear();
    }
    sutty::diagnostics::SetSinkForTesting(&CaptureDiagnostics, nullptr);
}
#else
inline void BeginDiagnosticsCapture() {}
#endif

bool CheckEndDiagnostics(const char* label,
                         std::initializer_list<const char*> expected)
{
#if defined(SUTTY_DIAGNOSTICS)
    std::vector<std::string> actual;
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        actual = g_diag_lines;
    }
    if (actual.size() != expected.size()) {
        std::printf("FAIL %s line-count actual=%llu expected=%llu\n", label,
                    static_cast<unsigned long long>(actual.size()),
                    static_cast<unsigned long long>(expected.size()));
        for (const std::string& line : actual) {
            std::printf("  actual: %s\n", line.c_str());
        }
        return false;
    }
    std::size_t index = 0;
    for (const char* expected_line : expected) {
        if (actual[index] != expected_line) {
            std::printf("FAIL %s line=%llu actual=\"%s\" expected=\"%s\"\n",
                        label, static_cast<unsigned long long>(index),
                        actual[index].c_str(), expected_line);
            return false;
        }
        ++index;
    }
    return true;
#else
    (void)label;
    (void)expected;
    return true;
#endif
}

TextRange MakeRange(std::uint64_t start_line, unsigned start_column,
                    std::uint64_t end_line, unsigned end_column)
{
    TextRange range;
    range.start.line_id = start_line;
    range.start.column = start_column;
    range.end.line_id = end_line;
    range.end.column = end_column;
    return range;
}

std::wstring RowText(const ScreenSnapshot& snapshot, unsigned row)
{
    std::wstring text;
    if (row >= snapshot.lines.size()) {
        return text;
    }
    for (const Cell& cell : snapshot.lines[row].cells) {
        if (cell.width_cells != 0) {
            text += cell.cluster;
        }
    }
    while (!text.empty() && text.back() == L' ') {
        text.pop_back();
    }
    return text;
}

bool SnapshotContains(const ScreenSnapshot& snapshot, const std::wstring& text)
{
    for (unsigned row = 0; row < snapshot.rows; ++row) {
        if (RowText(snapshot, row).find(text) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

struct FakeState {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> trace;
    std::deque<std::string> stdout_chunks;
    std::size_t stderr_bytes = 0;
    bool block_connect = false;
    bool connect_released = false;
    bool block_write = false;
    bool write_released = false;
    bool closed = false;
    // Remote-history exec responses. Guarded by mutex so the worker thread and
    // the test thread can coordinate latest-wins/discard scenarios.
    bool history_exec_ok = true;
    bool history_exec_truncated = false;
    int history_exec_exit_status = 0;
    std::string history_exec_stdout;
    std::string history_exec_last_command;
    unsigned history_exec_last_timeout_ms = 0;
    int history_exec_calls = 0;
    bool block_history_exec = false;
    bool history_exec_started = false;
    bool history_exec_release = false;
    // RC-02 directory-query exec responses, independent of history exec.
    bool cd_exec_ok = true;
    bool cd_exec_truncated = false;
    bool cd_exec_timeout = false;
    int cd_exec_exit_status = 0;
    std::string cd_exec_stdout;
    std::string cd_exec_last_command;
    unsigned cd_exec_last_timeout_ms = 0;
    int cd_exec_calls = 0;
    bool block_cd_exec = false;
    bool cd_exec_started = false;
    bool cd_exec_release = false;
    // RC-05 tmux probe exec responses, independent of history and cd exec.
    bool tmux_exec_ok = true;
    bool tmux_exec_truncated = false;
    bool tmux_exec_timeout = false;
    int tmux_exec_exit_status = 0;
    std::string tmux_exec_stdout;
    std::string tmux_exec_last_command;
    unsigned tmux_exec_last_timeout_ms = 0;
    std::size_t tmux_exec_last_max_output_bytes = 0;
    int tmux_exec_calls = 0;
    bool block_tmux_exec = false;
    bool tmux_exec_started = false;
    bool tmux_exec_release = false;
    std::atomic<bool> connect_ok{true};
    std::atomic<int> connect_failures{0};
    std::atomic<int> connect_stage{
        static_cast<int>(sutty::ssh::SshStage::kTcpConnect)};
    std::atomic<int> connect_source{
        static_cast<int>(sutty::ssh::SshErrorSource::kInternal)};
    std::atomic<bool> auth_ok{true};
    std::atomic<bool> open_ok{true};
    std::atomic<bool> resize_ok{true};
    std::atomic<bool> write_ok{true};
    std::atomic<bool> poll_ok{true};
    std::atomic<int> poll_error_code{1};
    std::atomic<bool> poll_keepalive_hint{false};
    std::atomic<bool> saw_password{false};
    std::atomic<int> close_count{0};
    std::atomic<int> stdout_reads{0};

    void Record(const std::string& value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        trace.push_back(value);
        cv.notify_all();
    }

    std::vector<std::string> Trace()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return trace;
    }

    std::size_t CountPrefix(const std::string& prefix)
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t count = 0;
        for (const std::string& item : trace) {
            if (item.rfind(prefix, 0) == 0) {
                ++count;
            }
        }
        return count;
    }

    bool Contains(const std::string& value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return std::find(trace.begin(), trace.end(), value) != trace.end();
    }

    void PushStdout(std::string bytes)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stdout_chunks.push_back(std::move(bytes));
        }
        cv.notify_all();
    }

    void SetRemoteClosed()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
        }
        cv.notify_all();
    }

    void StartSession()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = false;
            connect_released = false;
        }
        poll_ok.store(true, std::memory_order_relaxed);
        poll_keepalive_hint.store(false, std::memory_order_relaxed);
        poll_error_code.store(1, std::memory_order_relaxed);
        cv.notify_all();
    }

    void SetHistoryExecResponse(std::string stdout_text, bool ok = true,
                                bool truncated = false)
    {
        std::lock_guard<std::mutex> lock(mutex);
        history_exec_stdout = std::move(stdout_text);
        history_exec_ok = ok;
        history_exec_truncated = truncated;
    }

    void SetBlockHistoryExec(bool block)
    {
        std::lock_guard<std::mutex> lock(mutex);
        block_history_exec = block;
        if (block) {
            history_exec_started = false;
            history_exec_release = false;
        }
        cv.notify_all();
    }

    void ReleaseHistoryExec()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            history_exec_release = true;
        }
        cv.notify_all();
    }

    bool HistoryExecStarted()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return history_exec_started;
    }

    int HistoryExecCalls()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return history_exec_calls;
    }

    std::string HistoryExecLastCommand()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return history_exec_last_command;
    }

    unsigned HistoryExecLastTimeoutMs()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return history_exec_last_timeout_ms;
    }

    void SetCdExecResponse(std::string stdout_text, bool ok = true,
                           bool truncated = false, bool timeout = false,
                           int exit_status = 0)
    {
        std::lock_guard<std::mutex> lock(mutex);
        cd_exec_stdout = std::move(stdout_text);
        cd_exec_ok = ok;
        cd_exec_truncated = truncated;
        cd_exec_timeout = timeout;
        cd_exec_exit_status = exit_status;
    }

    void SetBlockCdExec(bool block)
    {
        std::lock_guard<std::mutex> lock(mutex);
        block_cd_exec = block;
        if (block) {
            cd_exec_started = false;
            cd_exec_release = false;
        }
        cv.notify_all();
    }

    void ReleaseCdExec()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            cd_exec_release = true;
        }
        cv.notify_all();
    }

    bool CdExecStarted()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return cd_exec_started;
    }

    int CdExecCalls()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return cd_exec_calls;
    }

    std::string CdExecLastCommand()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return cd_exec_last_command;
    }

    unsigned CdExecLastTimeoutMs()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return cd_exec_last_timeout_ms;
    }

    void SetTmuxExecResponse(std::string stdout_text, bool ok = true,
                             bool truncated = false, bool timeout = false,
                             int exit_status = 0)
    {
        std::lock_guard<std::mutex> lock(mutex);
        tmux_exec_stdout = std::move(stdout_text);
        tmux_exec_ok = ok;
        tmux_exec_truncated = truncated;
        tmux_exec_timeout = timeout;
        tmux_exec_exit_status = exit_status;
    }

    void SetBlockTmuxExec(bool block)
    {
        std::lock_guard<std::mutex> lock(mutex);
        block_tmux_exec = block;
        if (block) {
            tmux_exec_started = false;
            tmux_exec_release = false;
        }
        cv.notify_all();
    }

    void ReleaseTmuxExec()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            tmux_exec_release = true;
        }
        cv.notify_all();
    }

    bool TmuxExecStarted()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return tmux_exec_started;
    }

    int TmuxExecCalls()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return tmux_exec_calls;
    }

    std::string TmuxExecLastCommand()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return tmux_exec_last_command;
    }

    unsigned TmuxExecLastTimeoutMs()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return tmux_exec_last_timeout_ms;
    }

    std::size_t TmuxExecLastMaxOutputBytes()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return tmux_exec_last_max_output_bytes;
    }

    void ReleaseConnect()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            connect_released = true;
        }
        cv.notify_all();
    }

    void ReleaseWrite()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            write_released = true;
        }
        cv.notify_all();
    }

    void FailPoll()
    {
        poll_ok.store(false);
        cv.notify_all();
    }

    void FailPollAsKeepAlive()
    {
        poll_error_code.store(10054);
        poll_keepalive_hint.store(true);
        poll_ok.store(false);
        cv.notify_all();
    }

    void Close()
    {
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!closed) {
                closed = true;
                first = true;
            }
        }
        close_count.fetch_add(1);
        if (first) {
            try {
                Record("close");
            } catch (...) {
            }
        }
        cv.notify_all();
    }
};

void SetSshError(sutty::ssh::SshError* error, sutty::ssh::SshStage stage,
                 const wchar_t* detail,
                 sutty::ssh::SshErrorSource source =
                     sutty::ssh::SshErrorSource::kInternal)
{
    if (error == nullptr) {
        return;
    }
    error->stage = stage;
    error->source = source;
    error->code = 1;
    error->detail = detail;
}

class FakeSshSession final : public sutty::ssh::SshSession {
public:
    explicit FakeSshSession(std::shared_ptr<FakeState> state)
        : state_(std::move(state)) {}

    bool Connect(const sutty::ssh::SshEndpointConfig& endpoint,
                 const sutty::ssh::SshTerminalConfig& terminal,
                 sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        state_->Record("connect");
        state_->Record("connect_grid:" + std::to_string(terminal.columns) + "x" +
                       std::to_string(terminal.rows));
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            if (state_->block_connect) {
                state_->cv.wait(lock, [this]() {
                    return state_->connect_released;
                });
            }
        }
        if (state_->connect_failures.load() > 0) {
            state_->connect_failures.fetch_sub(1);
            SetSshError(
                error,
                static_cast<sutty::ssh::SshStage>(state_->connect_stage.load()),
                L"fake connect failure",
                static_cast<sutty::ssh::SshErrorSource>(
                    state_->connect_source.load()));
            state_value_.store(sutty::ssh::SshSessionState::kFailed);
            return false;
        }
        if (!state_->connect_ok.load()) {
            SetSshError(
                error,
                static_cast<sutty::ssh::SshStage>(state_->connect_stage.load()),
                L"fake connect failure",
                static_cast<sutty::ssh::SshErrorSource>(
                    state_->connect_source.load()));
            state_value_.store(sutty::ssh::SshSessionState::kFailed);
            return false;
        }
        endpoint_ = endpoint;
        terminal_ = terminal;
        state_value_.store(sutty::ssh::SshSessionState::kConnected);
        return true;
    }

    bool Authenticate(const sutty::ssh::SshAuthConfig& auth,
                      sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        state_->saw_password.store(auth.password == L"secret");
        state_->Record("auth");
        if (!state_->auth_ok.load()) {
            SetSshError(error, sutty::ssh::SshStage::kAuth,
                        L"fake authentication failure");
            state_value_.store(sutty::ssh::SshSessionState::kConnected);
            return false;
        }
        state_value_.store(sutty::ssh::SshSessionState::kAuthenticated);
        return true;
    }

    bool OpenShell(sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        state_->Record("open");
        if (!state_->open_ok.load()) {
            SetSshError(error, sutty::ssh::SshStage::kChannel,
                        L"fake shell failure");
            state_value_.store(sutty::ssh::SshSessionState::kAuthenticated);
            return false;
        }
        state_value_.store(sutty::ssh::SshSessionState::kShell);
        return true;
    }

    bool Resize(unsigned columns, unsigned rows,
                sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        state_->Record("resize:" + std::to_string(columns) + "x" +
                       std::to_string(rows));
        if (!state_->resize_ok.load()) {
            SetSshError(error, sutty::ssh::SshStage::kIo,
                        L"fake resize failure");
            return false;
        }
        return true;
    }

    sutty::ssh::SshPollResult Poll(int timeout_ms,
                                   sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        std::unique_lock<std::mutex> lock(state_->mutex);
        const auto has_data = [this]() {
            return !state_->poll_ok.load() || state_->closed ||
                   !state_->stdout_chunks.empty() || state_->stderr_bytes > 0;
        };
        if (!has_data() && timeout_ms > 0) {
            state_->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                has_data);
        }

        sutty::ssh::SshPollResult result;
        if (!state_->poll_ok.load()) {
            SetSshError(error, sutty::ssh::SshStage::kIo,
                        state_->poll_keepalive_hint.load()
                            ? L"keepalive probe failed"
                            : L"fake poll failure");
            if (error != nullptr) {
                error->code = state_->poll_error_code.load();
            }
            return result;
        }
        if (state_->closed) {
            result.closed = true;
            return result;
        }
        result.stdout_readable = !state_->stdout_chunks.empty();
        result.stderr_readable = state_->stderr_bytes > 0;
        result.writable = true;
        result.timeout = !result.stdout_readable && !result.stderr_readable;
        return result;
    }

    std::size_t ReadStdout(char* buffer, std::size_t capacity,
                           sutty::ssh::SshError* error) override
    {
        state_->stdout_reads.fetch_add(1, std::memory_order_relaxed);
        if (error != nullptr) {
            error->Clear();
        }
        if (buffer == nullptr || capacity == 0) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stdout_chunks.empty()) {
            return 0;
        }
        std::string bytes = std::move(state_->stdout_chunks.front());
        state_->stdout_chunks.pop_front();
        if (bytes.size() > capacity) {
            std::string remainder = bytes.substr(capacity);
            state_->stdout_chunks.push_front(std::move(remainder));
            bytes.resize(capacity);
        }
        std::copy(bytes.begin(), bytes.end(), buffer);
        return bytes.size();
    }

    std::size_t ReadStderr(char* buffer, std::size_t capacity,
                           sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        if (buffer == nullptr || capacity == 0) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        const std::size_t count = std::min(capacity, state_->stderr_bytes);
        std::fill(buffer, buffer + count, 'e');
        state_->stderr_bytes -= count;
        return count;
    }

    bool Write(const char* data, std::size_t size,
               sutty::ssh::SshError* error) override
    {
        if (error != nullptr) {
            error->Clear();
        }
        state_->Record("write:" + std::string(data, size));
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            if (state_->block_write) {
                state_->cv.wait(lock, [this]() {
                    return state_->write_released;
                });
            }
        }
        if (!state_->write_ok.load()) {
            SetSshError(error, sutty::ssh::SshStage::kIo,
                        L"fake write failure");
            return false;
        }
        return true;
    }

    void Close() noexcept override
    {
        state_value_.store(sutty::ssh::SshSessionState::kClosed);
        try {
            state_->Close();
        } catch (...) {
        }
    }

    bool ExecuteReadOnlyCommand(std::string_view command,
                                std::size_t max_output_bytes,
                                std::string* stdout_text, bool* truncated,
                                int* exit_status,
                                sutty::ssh::SshError* error) override
    {
        if (stdout_text != nullptr) {
            stdout_text->clear();
        }
        if (truncated != nullptr) {
            *truncated = false;
        }
        if (exit_status != nullptr) {
            *exit_status = 0;
        }
        if (error != nullptr) {
            error->Clear();
        }
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->history_exec_last_command.assign(command.data(), command.size());
        ++state_->history_exec_calls;
        state_->history_exec_started = true;
        state_->cv.notify_all();
        if (state_->block_history_exec && !state_->history_exec_release) {
            state_->cv.wait(lock, [this]() {
                return state_->history_exec_release;
            });
        }
        if (!state_->history_exec_ok) {
            SetSshError(error, sutty::ssh::SshStage::kIo,
                        L"fake history exec failure");
            return false;
        }
        std::string output = state_->history_exec_stdout;
        if (max_output_bytes > 0 && output.size() > max_output_bytes) {
            output.resize(max_output_bytes);
            if (truncated != nullptr) {
                *truncated = true;
            }
        } else if (truncated != nullptr) {
            *truncated = state_->history_exec_truncated;
        }
        if (stdout_text != nullptr) {
            *stdout_text = std::move(output);
        }
        if (exit_status != nullptr) {
            *exit_status = state_->history_exec_exit_status;
        }
        return true;
    }

    bool ExecuteReadOnlyCommand(std::string_view command,
                                std::size_t max_output_bytes,
                                std::uint32_t timeout_ms,
                                std::string* stdout_text, bool* truncated,
                                int* exit_status,
                                sutty::ssh::SshError* error) override
    {
        if (stdout_text != nullptr) {
            stdout_text->clear();
        }
        if (truncated != nullptr) {
            *truncated = false;
        }
        if (exit_status != nullptr) {
            *exit_status = 0;
        }
        if (error != nullptr) {
            error->Clear();
        }
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (command.find("tmux list-clients") != std::string_view::npos) {
            state_->tmux_exec_last_command.assign(command.data(),
                                                  command.size());
            state_->tmux_exec_last_timeout_ms = timeout_ms;
            state_->tmux_exec_last_max_output_bytes = max_output_bytes;
            ++state_->tmux_exec_calls;
            state_->tmux_exec_started = true;
            state_->cv.notify_all();
            if (state_->block_tmux_exec && !state_->tmux_exec_release) {
                state_->cv.wait(lock, [this]() {
                    return state_->tmux_exec_release;
                });
            }
            if (!state_->tmux_exec_ok) {
                if (error != nullptr) {
                    error->stage = sutty::ssh::SshStage::kIo;
                    error->source = sutty::ssh::SshErrorSource::kInternal;
                    error->code = state_->tmux_exec_timeout ? 1460 : 1;
                    error->detail = state_->tmux_exec_timeout
                                        ? L"read-only command timed out"
                                        : L"fake tmux exec failure";
                }
                return false;
            }
            std::string tmux_output = state_->tmux_exec_stdout;
            if (max_output_bytes > 0 &&
                tmux_output.size() > max_output_bytes) {
                tmux_output.resize(max_output_bytes);
                if (truncated != nullptr) {
                    *truncated = true;
                }
            } else if (truncated != nullptr) {
                *truncated = state_->tmux_exec_truncated;
            }
            if (stdout_text != nullptr) {
                *stdout_text = std::move(tmux_output);
            }
            if (exit_status != nullptr) {
                *exit_status = state_->tmux_exec_exit_status;
            }
            return true;
        }
        if (command.find("HISTFILE") != std::string_view::npos) {
            state_->history_exec_last_command.assign(command.data(),
                                                     command.size());
            state_->history_exec_last_timeout_ms = timeout_ms;
            ++state_->history_exec_calls;
            state_->history_exec_started = true;
            state_->cv.notify_all();
            if (state_->block_history_exec && !state_->history_exec_release) {
                state_->cv.wait(lock, [this]() {
                    return state_->history_exec_release;
                });
            }
            if (!state_->history_exec_ok) {
                if (error != nullptr) {
                    error->stage = sutty::ssh::SshStage::kIo;
                    error->source = sutty::ssh::SshErrorSource::kInternal;
                    error->code = state_->cd_exec_timeout ? 1460 : 1;
                    error->detail = state_->cd_exec_timeout
                                        ? L"read-only command timed out"
                                        : L"fake history exec failure";
                }
                return false;
            }
            std::string history_output = state_->history_exec_stdout;
            if (max_output_bytes > 0 &&
                history_output.size() > max_output_bytes) {
                history_output.resize(max_output_bytes);
                if (truncated != nullptr) {
                    *truncated = true;
                }
            } else if (truncated != nullptr) {
                *truncated = state_->history_exec_truncated;
            }
            if (stdout_text != nullptr) {
                *stdout_text = std::move(history_output);
            }
            if (exit_status != nullptr) {
                *exit_status = state_->history_exec_exit_status;
            }
            return true;
        }
        state_->cd_exec_last_command.assign(command.data(), command.size());
        state_->cd_exec_last_timeout_ms = timeout_ms;
        ++state_->cd_exec_calls;
        state_->cd_exec_started = true;
        state_->cv.notify_all();
        if (state_->block_cd_exec && !state_->cd_exec_release) {
            state_->cv.wait(lock, [this]() {
                return state_->cd_exec_release;
            });
        }
        if (!state_->cd_exec_ok) {
            if (error != nullptr) {
                error->stage = sutty::ssh::SshStage::kIo;
                error->source = sutty::ssh::SshErrorSource::kInternal;
                // 1460 is Win32 ERROR_TIMEOUT, preserved from libssh2 timeout.
                error->code = state_->cd_exec_timeout ? 1460 : 1;
                error->detail = state_->cd_exec_timeout
                                    ? L"read-only command timed out"
                                    : L"fake cd exec failure";
            }
            return false;
        }
        std::string output = state_->cd_exec_stdout;
        if (max_output_bytes > 0 && output.size() > max_output_bytes) {
            output.resize(max_output_bytes);
            if (truncated != nullptr) {
                *truncated = true;
            }
        } else if (truncated != nullptr) {
            *truncated = state_->cd_exec_truncated;
        }
        if (stdout_text != nullptr) {
            *stdout_text = std::move(output);
        }
        if (exit_status != nullptr) {
            *exit_status = state_->cd_exec_exit_status;
        }
        return true;
    }

    sutty::ssh::SshSessionState state() const noexcept override
    {
        return state_value_.load();
    }

private:
    std::shared_ptr<FakeState> state_;
    std::atomic<sutty::ssh::SshSessionState> state_value_{
        sutty::ssh::SshSessionState::kIdle};
    sutty::ssh::SshEndpointConfig endpoint_;
    sutty::ssh::SshTerminalConfig terminal_;
};

class RecordingObserver final : public SessionObserver {
public:
    bool OnSessionNotification(SessionNotification notification) noexcept override
    {
        if (notification == SessionNotification::kFrameReady) {
            frame_count_.fetch_add(1);
        } else if (notification == SessionNotification::kSearchReady) {
            search_count_.fetch_add(1);
        } else if (notification == SessionNotification::kRevealReady) {
            reveal_count_.fetch_add(1);
        } else if (notification == SessionNotification::kHistoryReady) {
            history_count_.fetch_add(1);
        } else if (notification == SessionNotification::kCdDirectoryReady) {
            cd_count_.fetch_add(1);
        } else if (notification == SessionNotification::kTmuxStateReady) {
            tmux_count_.fetch_add(1);
        } else {
            state_count_.fetch_add(1);
        }
        return true;
    }

    int frame_count() const noexcept { return frame_count_.load(); }
    int state_count() const noexcept { return state_count_.load(); }
    int search_count() const noexcept { return search_count_.load(); }
    int reveal_count() const noexcept { return reveal_count_.load(); }
    int history_count() const noexcept { return history_count_.load(); }
    int cd_count() const noexcept { return cd_count_.load(); }
    int tmux_count() const noexcept { return tmux_count_.load(); }

private:
    std::atomic<int> frame_count_{0};
    std::atomic<int> state_count_{0};
    std::atomic<int> search_count_{0};
    std::atomic<int> reveal_count_{0};
    std::atomic<int> history_count_{0};
    std::atomic<int> cd_count_{0};
    std::atomic<int> tmux_count_{0};
};

class FailOnceFrameObserver final : public SessionObserver {
public:
    bool OnSessionNotification(SessionNotification notification) noexcept override
    {
        if (notification != SessionNotification::kFrameReady) {
            return true;
        }
        notification_calls_.fetch_add(1);
        if (fail_next_.exchange(false)) {
            return false;
        }
        delivered_.fetch_add(1);
        return true;
    }

    int delivered() const noexcept { return delivered_.load(); }
    int calls() const noexcept { return notification_calls_.load(); }
    void arm_failure() noexcept { fail_next_.store(true); }

private:
    std::atomic<bool> fail_next_{true};
    std::atomic<int> notification_calls_{0};
    std::atomic<int> delivered_{0};
};

sutty::ssh::SshSessionConfig MakeConfig()
{
    sutty::ssh::SshSessionConfig config;
    config.endpoint.host = L"fake.test";
    config.endpoint.port = 22;
    config.endpoint.user = L"alice";
    config.endpoint.connect_timeout_ms = 1000;
    config.terminal.term = L"xterm-256color";
    config.terminal.columns = 80;
    config.terminal.rows = 24;
    config.auth.method = sutty::ssh::SshAuthMethod::kPassword;
    config.auth.password = L"secret";
    return config;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, unsigned timeout_ms = kWaitMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

bool WaitForState(SessionWorker& worker, SessionState state,
                  unsigned timeout_ms = kWaitMs)
{
    return WaitUntil([&worker, state]() {
        return worker.status().state == state;
    }, timeout_ms);
}

FrameSnapshotPtr WaitForFrameText(SessionWorker& worker,
                                  const std::wstring& text,
                                  unsigned timeout_ms = kWaitMs)
{
    FrameSnapshotPtr found;
    WaitUntil([&worker, &text, &found]() {
        FrameSnapshotPtr frame = worker.TakeLatestFrame();
        if (!frame) {
            return false;
        }
        if (SnapshotContains(frame->screen, text)) {
            found = std::move(frame);
            return true;
        }
        return false;
    }, timeout_ms);
    return found;
}

FrameSnapshotPtr WaitForFrameSize(SessionWorker& worker, unsigned rows,
                                  unsigned cols,
                                  unsigned timeout_ms = kWaitMs)
{
    FrameSnapshotPtr found;
    WaitUntil([&worker, rows, cols, &found]() {
        FrameSnapshotPtr frame = worker.TakeLatestFrame();
        if (!frame) {
            return false;
        }
        if (frame->screen.rows == rows && frame->screen.cols == cols) {
            found = std::move(frame);
            return true;
        }
        return false;
    }, timeout_ms);
    return found;
}

template <typename Predicate>
FrameSnapshotPtr WaitForFrameIf(SessionWorker& worker, Predicate predicate,
                                unsigned timeout_ms = kWaitMs)
{
    FrameSnapshotPtr found;
    WaitUntil([&worker, &predicate, &found]() {
        FrameSnapshotPtr frame = worker.TakeLatestFrame();
        if (!frame || !predicate(*frame)) {
            return false;
        }
        found = std::move(frame);
        return true;
    }, timeout_ms);
    return found;
}

FrameSnapshotPtr WaitForScrollOffset(SessionWorker& worker, int offset,
                                     unsigned timeout_ms = kWaitMs)
{
    return WaitForFrameIf(worker, [offset](const FrameSnapshot& frame) {
        return frame.screen.scroll_offset == offset;
    }, timeout_ms);
}

SearchResultPtr WaitForSearchResult(SessionWorker& worker,
                                    std::uint64_t request_id,
                                    unsigned timeout_ms = kWaitMs)
{
    SearchResultPtr found;
    WaitUntil([&worker, request_id, &found]() {
        SearchResultPtr result = worker.TakeSearchResult();
        if (!result || result->request_id != request_id) {
            return false;
        }
        found = std::move(result);
        return true;
    }, timeout_ms);
    return found;
}

RevealResult WaitForRevealResult(SessionWorker& worker,
                                 std::uint64_t request_id,
                                 unsigned timeout_ms = kWaitMs)
{
    RevealResult found;
    WaitUntil([&worker, request_id, &found]() {
        RevealResult result;
        if (!worker.TakeRevealResult(&result) ||
            result.request_id != request_id) {
            return false;
        }
        found = std::move(result);
        return true;
    }, timeout_ms);
    return found;
}

RemoteHistoryResult WaitForRemoteHistoryResult(
    SessionWorker& worker, std::uint64_t request_id,
    unsigned timeout_ms = kWaitMs)
{
    RemoteHistoryResult found;
    WaitUntil([&worker, request_id, &found]() {
        RemoteHistoryResult result;
        if (!worker.TakeRemoteHistoryResult(&result) ||
            result.request_id != request_id) {
            return false;
        }
        found = std::move(result);
        return true;
    }, timeout_ms);
    return found;
}

CdDirectoryResult WaitForCdDirectoryResult(
    SessionWorker& worker, std::uint64_t request_id,
    unsigned timeout_ms = kWaitMs)
{
    CdDirectoryResult found;
    WaitUntil([&worker, request_id, &found]() {
        CdDirectoryResult result;
        if (!worker.TakeCdDirectoryResult(&result) ||
            result.request_id != request_id) {
            return false;
        }
        found = std::move(result);
        return true;
    }, timeout_ms);
    return found;
}

TmuxStateResult WaitForTmuxStateResult(
    SessionWorker& worker, std::uint64_t request_id,
    unsigned timeout_ms = kWaitMs)
{
    TmuxStateResult found;
    WaitUntil([&worker, request_id, &found]() {
        TmuxStateResult result;
        if (!worker.TakeTmuxStateResult(&result) ||
            result.request_id != request_id) {
            return false;
        }
        found = std::move(result);
        return true;
    }, timeout_ms);
    return found;
}

FrameSnapshotPtr WaitForLineAtRow(SessionWorker& worker,
                                  std::uint64_t line_id, unsigned row,
                                  unsigned timeout_ms = kWaitMs)
{
    return WaitForFrameIf(
        worker,
        [line_id, row](const FrameSnapshot& frame) {
            return row < frame.screen.lines.size() &&
                   frame.screen.lines[row].line_id == line_id;
        },
        timeout_ms);
}

FrameSnapshotPtr WaitForFrameNewer(SessionWorker& worker,
                                   std::uint64_t generation,
                                   unsigned timeout_ms = kWaitMs)
{
    return WaitForFrameIf(worker, [generation](const FrameSnapshot& frame) {
        return frame.generation > generation;
    }, timeout_ms);
}

void PushNumberedLines(FakeState& state, int first, int count)
{
    std::string bytes;
    for (int i = first; i < first + count; ++i) {
        char line[32] = {};
        std::snprintf(line, sizeof(line), "line%02d\r\n", i);
        bytes += line;
    }
    state.PushStdout(std::move(bytes));
}

std::unique_ptr<SessionWorker> MakeWorker(
    const std::shared_ptr<FakeState>& state,
    SessionObserver* observer,
    sutty::session::detail::SessionWorkerTestHooks* hooks)
{
    auto fake = std::make_unique<FakeSshSession>(state);
    return sutty::session::detail::CreateSessionWorkerWithSshSession(
        MakeConfig(), std::move(fake), observer, hooks);
}

std::unique_ptr<SessionWorker> MakeFactoryWorker(
    const std::shared_ptr<FakeState>& state,
    RecordingObserver* observer,
    sutty::session::detail::SessionWorkerTestHooks* hooks,
    std::atomic<int>* factory_calls)
{
    auto factory = [state, factory_calls]() {
        factory_calls->fetch_add(1);
        state->StartSession();
        return std::make_unique<FakeSshSession>(state);
    };
    return sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
        MakeConfig(), std::move(factory), observer, hooks);
}

bool TestCapacityContract()
{
    bool ok = true;
    ok &= CheckInt("capacity.limit",
                   static_cast<int>(sutty::session::kMaxLiveSessions), 32);
    ok &= CheckWString("capacity.name",
                       SessionErrorCodeName(SessionErrorCode::kCapacity),
                       L"capacity");
    return ok;
}

bool TestStartupAndSecrets()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("startup.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError start_error;
    SessionError pre_scroll_error;
    ok &= CheckBool("startup.scroll_before_start",
                    worker->PostScroll(0, &pre_scroll_error), false);
    ok &= CheckCode("startup.scroll_before_start.code", pre_scroll_error.code,
                    SessionErrorCode::kNotInitialized);
    ok &= CheckBool("startup.start", worker->Start(&start_error), true);
    ok &= CheckBool("startup.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    ok &= CheckBool("startup.auth_retained",
                    hooks.auth_secrets_cleared.load(), false);
    sutty::ssh::SshSessionConfig copied_while_running;
    ok &= CheckBool("startup.copy_config",
                    worker->CopyConnectionConfig(&copied_while_running), true);
    ok &= CheckBool("startup.copy_config.password",
                    copied_while_running.auth.password == L"secret", true);
    ok &= CheckBool("startup.copy_config.host",
                    copied_while_running.endpoint.host == L"fake.test", true);
    copied_while_running.ClearSecrets();
    ok &= CheckBool("startup.saw_password", state->saw_password.load(), true);

    const std::vector<std::string> trace = state->Trace();
    const auto connect = std::find(trace.begin(), trace.end(), "connect");
    const auto auth = std::find(trace.begin(), trace.end(), "auth");
    const auto open = std::find(trace.begin(), trace.end(), "open");
    ok &= CheckBool("startup.order.connect", connect != trace.end(), true);
    ok &= CheckBool("startup.order.auth",
                    auth != trace.end() && connect < auth, true);
    ok &= CheckBool("startup.order.open",
                    open != trace.end() && auth < open, true);

    FrameSnapshotPtr initial = worker->TakeLatestFrame();
    ok &= CheckBool("startup.frame", initial != nullptr, true);
    if (initial) {
        ok &= CheckInt("startup.generation",
                       static_cast<int>(initial->generation), 1);
        ok &= CheckInt("startup.rows",
                       static_cast<int>(initial->screen.rows), 24);
        ok &= CheckInt("startup.cols",
                       static_cast<int>(initial->screen.cols), 80);
        ok &= CheckInt("startup.scroll_max",
                       initial->scroll_max_offset, 0);
        ok &= CheckInt("startup.scroll_offset",
                       initial->screen.scroll_offset, 0);
        ok &= CheckBool("startup.full", initial->full_repaint, true);
    }

    worker->RequestStop();
    const int frames_at_stop = observer.frame_count();
    const int states_at_stop = observer.state_count();
    ok &= CheckBool("startup.stopped",
                    worker->WaitForStopped(kWaitMs), true);
    const SessionStatus stopped = worker->status();
    ok &= CheckInt("startup.state", static_cast<int>(stopped.state),
                   static_cast<int>(SessionState::kClosed));
    ok &= CheckReason("startup.end_reason", stopped.end_reason,
                      SessionEndReason::kUserStop);
    ok &= CheckInt("startup.close_count", state->close_count.load(), 1);
    ok &= CheckBool("startup.auth_cleared_after_stop",
                    hooks.auth_secrets_cleared.load(), true);
    sutty::ssh::SshSessionConfig copied_after_stop;
    ok &= CheckBool("startup.copy_config_after_stop",
                    worker->CopyConnectionConfig(&copied_after_stop), true);
    ok &= CheckBool("startup.copy_config_after_stop.password",
                    copied_after_stop.auth.password.empty(), true);
    ok &= CheckBool("startup.copy_config_after_stop.host",
                    copied_after_stop.endpoint.host == L"fake.test", true);
    copied_after_stop.ClearSecrets();
    ok &= CheckInt("startup.no_frame_after_stop",
                   observer.frame_count(), frames_at_stop);
    ok &= CheckInt("startup.no_state_after_stop",
                   observer.state_count(), states_at_stop);

    SessionError post_error;
    ok &= CheckBool("startup.post_input",
                    worker->PostInput("x", &post_error), false);
    ok &= CheckCode("startup.post_input.code", post_error.code,
                    SessionErrorCode::kStopped);
    SessionError stopped_scroll_error;
    ok &= CheckBool("startup.scroll_after_stop",
                    worker->PostScroll(1, &stopped_scroll_error), false);
    ok &= CheckCode("startup.scroll_after_stop.code",
                    stopped_scroll_error.code, SessionErrorCode::kStopped);
    ok &= CheckBool("startup.empty_input", worker->PostInput({}, nullptr), true);
    return ok;
}

bool TestStartFailures()
{
    bool ok = true;

    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        state->connect_ok.store(false);
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("connect_fail.create", worker != nullptr, true);
        if (worker) {
            ok &= CheckBool("connect_fail.start", worker->Start(nullptr), true);
            ok &= CheckBool("connect_fail.failed",
                            WaitForState(*worker, SessionState::kFailed), true);
            const SessionStatus status = worker->status();
            ok &= CheckCode("connect_fail.code", status.error.code,
                            SessionErrorCode::kSshFailure);
            ok &= CheckReason("connect_fail.reason", status.end_reason,
                              SessionEndReason::kStartFailed);
            ok &= CheckInt("connect_fail.stage",
                           static_cast<int>(status.error.ssh_stage),
                           static_cast<int>(sutty::ssh::SshStage::kTcpConnect));
            ok &= CheckInt("connect_fail.ssh_code", status.error.ssh_code, 1);
            ok &= CheckBool("connect_fail.open_absent",
                            state->Contains("open"), false);
            ok &= CheckBool("connect_fail.secret_cleared",
                            hooks.auth_secrets_cleared.load(), true);
            ok &= CheckBool("connect_fail.close",
                            worker->WaitForStopped(kWaitMs), true);
            ok &= CheckInt("connect_fail.close_count",
                           state->close_count.load(), 1);
            ok &= CheckEndDiagnostics(
                "diag.connect_fail",
                {"sutty: level=info session.start",
                 "sutty: level=error session.start-failed reason=start-failed stage=tcp_connect source=internal code=1",
                 "sutty: level=error session.end reason=start-failed error=ssh_failure"});
        }
    }

    {
        auto state = std::make_shared<FakeState>();
        state->auth_ok.store(false);
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("auth_fail.create", worker != nullptr, true);
        if (worker) {
            ok &= CheckBool("auth_fail.start", worker->Start(nullptr), true);
            ok &= CheckBool("auth_fail.failed",
                            WaitForState(*worker, SessionState::kFailed), true);
            ok &= CheckBool("auth_fail.secret_cleared",
                            hooks.auth_secrets_cleared.load(), true);
            ok &= CheckBool("auth_fail.open_absent",
                            state->Contains("open"), false);
            const SessionStatus status = worker->status();
            ok &= CheckReason("auth_fail.reason", status.end_reason,
                              SessionEndReason::kStartFailed);
            ok &= CheckInt("auth_fail.stage",
                           static_cast<int>(status.error.ssh_stage),
                           static_cast<int>(sutty::ssh::SshStage::kAuth));
            ok &= CheckInt("auth_fail.source",
                           static_cast<int>(status.error.ssh_source),
                           static_cast<int>(sutty::ssh::SshErrorSource::kInternal));
            ok &= CheckInt("auth_fail.ssh_code", status.error.ssh_code, 1);
            ok &= CheckBool("auth_fail.close",
                            worker->WaitForStopped(kWaitMs), true);
        }
    }

    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
            [] {
                auto config = MakeConfig();
                config.endpoint.host.clear();
                return config;
            }(),
            std::make_unique<FakeSshSession>(state), &observer, &hooks);
        ok &= CheckBool("invalid.create", worker != nullptr, true);
        if (worker) {
            SessionError error;
            ok &= CheckBool("invalid.start", worker->Start(&error), false);
            ok &= CheckCode("invalid.code", error.code,
                            SessionErrorCode::kInvalidArgument);
            ok &= CheckBool("invalid.secret_cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckCode("invalid.status", status.error.code,
                            SessionErrorCode::kInvalidArgument);
            ok &= CheckReason("invalid.reason", status.end_reason,
                              SessionEndReason::kStartFailed);
            ok &= CheckBool("invalid.terminal",
                            worker->WaitForStopped(0), true);
            ok &= CheckInt("invalid.no_close", state->close_count.load(), 0);
            ok &= CheckEndDiagnostics(
                "diag.invalid",
                {"sutty: level=error session.start-failed reason=start-failed stage=config source=config code=87",
                 "sutty: level=error session.end reason=start-failed error=invalid_argument"});
        }
    }
    return ok;
}

bool TestProxyStageDiagnostics()
{
    bool ok = true;

    struct ProxyStageCase {
        sutty::ssh::SshStage stage;
        const char* name;
        const wchar_t* phrase;
    };
    const ProxyStageCase cases[] = {
        {sutty::ssh::SshStage::kProxyConnect, "proxy_connect",
         L"cannot reach proxy"},
        {sutty::ssh::SshStage::kProxyAuth, "proxy_auth",
         L"proxy authentication failed"},
        {sutty::ssh::SshStage::kProxyResponse, "proxy_response",
         L"proxy rejected connection"},
        {sutty::ssh::SshStage::kProxyProtocol, "proxy_protocol",
         L"proxy protocol error"},
    };

    for (const auto& test_case : cases) {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        state->connect_ok.store(false);
        state->connect_stage.store(static_cast<int>(test_case.stage));
        state->connect_source.store(
            static_cast<int>(sutty::ssh::SshErrorSource::kProxy));
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool((std::string(test_case.name) + ".create").c_str(),
                        worker != nullptr, true);
        if (!worker) {
            continue;
        }

        ok &= CheckBool((std::string(test_case.name) + ".start").c_str(),
                        worker->Start(nullptr), true);
        ok &= CheckBool(
            (std::string(test_case.name) + ".failed").c_str(),
            WaitForState(*worker, SessionState::kFailed), true);
        const SessionStatus status = worker->status();
        ok &= CheckInt((std::string(test_case.name) + ".stage").c_str(),
                       static_cast<int>(status.error.ssh_stage),
                       static_cast<int>(test_case.stage));
        ok &= CheckInt(
            (std::string(test_case.name) + ".source").c_str(),
            static_cast<int>(status.error.ssh_source),
            static_cast<int>(sutty::ssh::SshErrorSource::kProxy));
        const std::wstring dialog =
            sutty::session::BuildStartFailureText(status);
        ok &= CheckBool(
            (std::string(test_case.name) + ".phrase").c_str(),
            dialog.find(test_case.phrase) != std::wstring::npos, true);
        ok &= CheckBool(
            (std::string(test_case.name) + ".stop").c_str(),
            worker->WaitForStopped(kWaitMs), true);

        const std::string diag =
            std::string("sutty: level=error session.start-failed reason=start-failed stage=") +
            test_case.name + " source=proxy code=1";
        ok &= CheckEndDiagnostics(
            (std::string(test_case.name) + ".diag").c_str(),
            {"sutty: level=info session.start", diag.c_str(),
             "sutty: level=error session.end reason=start-failed error=ssh_failure"});
    }
    return ok;
}

bool TestStartSetupFailuresClearSecrets()
{
    bool ok = true;

    {
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.fail_model_allocation.store(true);
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("setup.model_secret.create", worker != nullptr, true);
        if (worker) {
            SessionError error;
            ok &= CheckBool("setup.model_secret.start", worker->Start(&error),
                            false);
            ok &= CheckCode("setup.model_secret.code", error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckBool("setup.model_secret.cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckCode("setup.model_secret.status", status.error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckReason("setup.model_secret.reason", status.end_reason,
                              SessionEndReason::kInternalFailure);
            ok &= CheckBool("setup.model_secret.no_connect",
                            state->Contains("connect"), false);
        }
    }

    {
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.fail_worker_thread.store(true);
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("setup.thread_secret.create", worker != nullptr, true);
        if (worker) {
            SessionError error;
            ok &= CheckBool("setup.thread_secret.start", worker->Start(&error),
                            false);
            ok &= CheckCode("setup.thread_secret.code", error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckBool("setup.thread_secret.cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckCode("setup.thread_secret.status", status.error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckReason("setup.thread_secret.reason", status.end_reason,
                              SessionEndReason::kInternalFailure);
            ok &= CheckBool("setup.thread_secret.no_connect",
                            state->Contains("connect"), false);
        }
    }
    return ok;
}

bool TestStartEarlyStop()
{
    bool ok = true;

    // RequestStop between Start's setup checks and its kIdle -> kStarting
    // transition: Start must publish a kClosed/kUserStop terminal state, clear
    // secrets outside the state lock and emit session.end even though no
    // worker thread was created.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        SessionWorker* raw = nullptr;
        auto factory = [&raw, state]() {
            raw->RequestStop();
            return std::make_unique<FakeSshSession>(state);
        };
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
                MakeConfig(), std::move(factory), &observer, &hooks);
        ok &= CheckBool("early_stop.create", worker != nullptr, true);
        if (worker) {
            raw = worker.get();
            SessionError error;
            ok &= CheckBool("early_stop.start", worker->Start(&error), false);
            ok &= CheckCode("early_stop.code", error.code,
                            SessionErrorCode::kStopped);
            ok &= CheckBool("early_stop.cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("early_stop.state", static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("early_stop.reason", status.end_reason,
                              SessionEndReason::kUserStop);
            ok &= CheckBool("early_stop.terminal",
                            worker->WaitForStopped(0), true);
            ok &= CheckBool("early_stop.no_connect",
                            state->Contains("connect"), false);
            ok &= CheckEndDiagnostics(
                "diag.early_stop",
                {"sutty: level=info session.end reason=user-stop error=none"});
        }
    }

    // Start called after RequestStop takes the "already closed" path. It must
    // produce the same terminal reason and session.end event.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("closed_start.create", worker != nullptr, true);
        if (worker) {
            worker->RequestStop();
            SessionError error;
            ok &= CheckBool("closed_start.start", worker->Start(&error), false);
            ok &= CheckCode("closed_start.code", error.code,
                            SessionErrorCode::kStopped);
            ok &= CheckBool("closed_start.cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("closed_start.state",
                           static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("closed_start.reason", status.end_reason,
                              SessionEndReason::kUserStop);
            ok &= CheckBool("closed_start.terminal",
                            worker->WaitForStopped(0), true);
            ok &= CheckBool("closed_start.no_connect",
                            state->Contains("connect"), false);
            ok &= CheckEndDiagnostics(
                "diag.closed_start",
                {"sutty: level=info session.end reason=user-stop error=none"});
        }
    }

    // RequestStop followed by a synchronous setup failure: the user-stop
    // terminal state wins and still publishes one session.end.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.fail_model_allocation.store(true);
        SessionWorker* raw = nullptr;
        auto factory = [&raw, state]() {
            raw->RequestStop();
            return std::make_unique<FakeSshSession>(state);
        };
        auto worker =
            sutty::session::detail::CreateSessionWorkerWithSshSessionFactory(
                MakeConfig(), std::move(factory), &observer, &hooks);
        ok &= CheckBool("early_fail.create", worker != nullptr, true);
        if (worker) {
            raw = worker.get();
            SessionError error;
            ok &= CheckBool("early_fail.start", worker->Start(&error), false);
            ok &= CheckCode("early_fail.code", error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckBool("early_fail.cleared",
                            hooks.auth_secrets_cleared.load(), true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("early_fail.state", static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("early_fail.reason", status.end_reason,
                              SessionEndReason::kUserStop);
            ok &= CheckEndDiagnostics(
                "diag.early_fail",
                {"sutty: level=info session.end reason=user-stop error=none"});
        }
    }

    return ok;
}

bool TestInputAndFrame()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("input.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial = worker->TakeLatestFrame();
    const std::uint64_t initial_generation =
        initial ? initial->generation : 0;

    SessionError error;
    ok &= CheckBool("input.post", worker->PostInput("echo hi\n", &error), true);
    ok &= CheckBool("input.write_seen",
                    WaitUntil([state]() {
                        return state->CountPrefix("write:") == 1;
                    }),
                    true);
    ok &= CheckBool("input.bytes", state->Contains("write:echo hi\n"), true);
    ok &= CheckBool("input.empty", worker->PostInput({}, nullptr), true);

    state->PushStdout("hello");
    FrameSnapshotPtr frame = WaitForFrameText(*worker, L"hello");
    ok &= CheckBool("input.frame", frame != nullptr, true);
    if (frame) {
        ok &= CheckBool("input.generation",
                        frame->generation > initial_generation, true);
        ok &= CheckInt("input.rows", static_cast<int>(frame->screen.rows), 24);
        ok &= CheckInt("input.cols", static_cast<int>(frame->screen.cols), 80);
    }
    ok &= CheckInt("input.state", static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));

    worker->RequestStop();
    ok &= CheckBool("input.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestFrameNotificationRetry()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    FailOnceFrameObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("notify.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    state->PushStdout("ready");
    ok &= CheckBool(
        "notify.initial_delivered",
        WaitUntil([&observer]() { return observer.delivered() >= 1; }), true);
    (void)worker->TakeLatestFrame();
    const int delivered_before = observer.delivered();
    observer.arm_failure();

    state->PushStdout("first");
    ok &= CheckBool(
        "notify.first_failed",
        WaitUntil([&observer]() { return observer.calls() >= 2; }), true);
    // Give the worker time to observe the false return and clear its pending
    // flag before the next publish; this is the behavior under test.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    state->PushStdout("second");
    ok &= CheckBool(
        "notify.second_delivered",
        WaitUntil([&observer, delivered_before]() {
            return observer.delivered() >= delivered_before + 1;
        }),
        true);

    worker->RequestStop();
    ok &= CheckBool("notify.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestTerminalResponses()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("response.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    state->PushStdout("\x1b[c");
    ok &= CheckBool(
        "response.da.data",
        WaitUntil([state]() {
            return state->Contains(std::string("write:\x1b[?1;2c"));
        }),
        true);
    ok &= CheckBool(
        "response.da.no_duplicate",
        state->CountPrefix("write:\x1b[?1;2c") == 1, true);

    state->PushStdout("\x1b[6n");
    ok &= CheckBool(
        "response.dsr.data",
        WaitUntil([state]() {
            return state->Contains(std::string("write:\x1b[1;1R"));
        }),
        true);
    ok &= CheckBool(
        "response.dsr.no_duplicate",
        state->CountPrefix("write:\x1b[1;1R") == 1, true);

    worker->RequestStop();
    ok &= CheckBool("response.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestKeyInput()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("key.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    sutty::terminal::KeyEvent key;
    key.key = sutty::terminal::Key::kUp;
    ok &= CheckBool("key.post_up", worker->PostKey(key, nullptr), true);
    ok &= CheckBool("key.up.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[A"));
                     }),
                    true);

    key.key = sutty::terminal::Key::kPageUp;
    ok &= CheckBool("key.post_page_up", worker->PostKey(key, nullptr), true);
    ok &= CheckBool("key.page_up.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[5~"));
                     }),
                    true);

    key.key = sutty::terminal::Key::kF5;
    key.control = true;
    ok &= CheckBool("key.post_ctrl_f5", worker->PostKey(key, nullptr), true);
    ok &= CheckBool("key.ctrl_f5.write", WaitUntil([state]() {
                         return state->Contains(
                             std::string("write:\x1b[15;5~"));
                     }),
                    true);

    // DECCKM is owned by the worker's ScreenModel; the UI only posts key
    // identity. A visible marker proves the mode change was consumed before
    // the next key is encoded.
    state->PushStdout("\x1b[?1hX");
    ok &= CheckBool("key.decckm.frame",
                    WaitForFrameText(*worker, L"X") != nullptr, true);
    key.key = sutty::terminal::Key::kUp;
    key.control = false;
    ok &= CheckBool("key.post_decckm", worker->PostKey(key, nullptr), true);
    ok &= CheckBool("key.decckm.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1bOA"));
                     }),
                    true);

    state->PushStdout("\x1b[?1lY");
    ok &= CheckBool("key.normal.frame",
                    WaitForFrameText(*worker, L"Y") != nullptr, true);
    ok &= CheckBool("key.post_normal", worker->PostKey(key, nullptr), true);
    ok &= CheckBool("key.normal.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[A"));
                     }),
                    true);
    key.key = sutty::terminal::Key::kLeft;
    key.control = false;
    key.alt = false;
    ok &= CheckBool("key.repeat.post", worker->PostKeyRepeated(key, 3, nullptr),
                    true);
    ok &= CheckBool("key.repeat.write", WaitUntil([state]() {
                         return state->Contains(
                             std::string("write:\x1b[D\x1b[D\x1b[D"));
                     }),
                    true);
    ok &= CheckBool("key.repeat.too_many",
                    worker->PostKeyRepeated(key,
                                            sutty::session::kInputKeyRepeatMax + 1,
                                            nullptr),
                    false);

    // DEC mode 2004 is tracked live by the worker, independent of whether the
    // UI has drained the corresponding frame yet.
    ok &= CheckBool("paste.live.initial", worker->bracketed_paste(), false);
    state->PushStdout("\x1b[?2004h");
    ok &= CheckBool("paste.live.enable", WaitUntil([&worker]() {
                         return worker->bracketed_paste();
                     }),
                    true);
    state->PushStdout("\x1b[?2004l");
    ok &= CheckBool("paste.live.disable", WaitUntil([&worker]() {
                         return !worker->bracketed_paste();
                     }),
                    true);

    worker->RequestStop();
    ok &= CheckBool("key.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestMouseInput()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("mouse.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    state->PushStdout("\x1b[?1006h\x1b[?1000hX");
    ok &= CheckBool("mouse.click.frame",
                    WaitForFrameText(*worker, L"X") != nullptr, true);

    sutty::terminal::MouseEvent mouse;
    mouse.action = sutty::terminal::MouseAction::kButtonDown;
    mouse.button = sutty::terminal::MouseButton::kLeft;
    mouse.row = 4;
    mouse.column = 2;
    ok &= CheckBool("mouse.post_down", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.down.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<0;3;5M"));
                     }),
                    true);

    mouse.action = sutty::terminal::MouseAction::kButtonUp;
    ok &= CheckBool("mouse.post_up", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.up.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<0;3;5m"));
                     }),
                    true);

    mouse.action = sutty::terminal::MouseAction::kButtonDown;
    mouse.button = sutty::terminal::MouseButton::kWheelUp;
    ok &= CheckBool("mouse.post_wheel", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.wheel.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<64;3;5M"));
                     }),
                    true);

    // 1002 must be consumed by the worker's model before drag encoding.
    state->PushStdout("\x1b[?1002hY");
    ok &= CheckBool("mouse.drag.frame",
                    WaitForFrameText(*worker, L"Y") != nullptr, true);
    mouse.action = sutty::terminal::MouseAction::kButtonDown;
    mouse.button = sutty::terminal::MouseButton::kLeft;
    mouse.row = 1;
    mouse.column = 1;
    ok &= CheckBool("mouse.drag.post_down", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.drag.down.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<0;2;2M"));
                     }),
                    true);

    mouse.action = sutty::terminal::MouseAction::kMove;
    mouse.button = sutty::terminal::MouseButton::kNone;
    mouse.row = 2;
    mouse.column = 2;
    ok &= CheckBool("mouse.drag.post_move", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.drag.move.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<32;3;3M"));
                     }),
                    true);

    mouse.action = sutty::terminal::MouseAction::kButtonUp;
    mouse.button = sutty::terminal::MouseButton::kLeft;
    ok &= CheckBool("mouse.drag.post_up", worker->PostMouse(mouse, nullptr), true);
    ok &= CheckBool("mouse.drag.up.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<0;3;3m"));
                     }),
                    true);

    worker->RequestStop();
    ok &= CheckBool("mouse.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestStaleInputAfterResize()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("stale.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    state->PushStdout("\x1b[?1006h\x1b[?1000hX");
    ok &= CheckBool("stale.mode.frame",
                    WaitForFrameText(*worker, L"X") != nullptr, true);

    ok &= CheckBool("stale.resize.post", worker->PostResize(20, 5, nullptr),
                    true);
    ok &= CheckBool("stale.resize.frame",
                    WaitForFrameSize(*worker, 5, 20) != nullptr, true);

    // A cell queued against the old 80x24 grid that no longer fits after the
    // shrink must be dropped, not escalated into a session failure.
    sutty::terminal::MouseEvent stale;
    stale.action = sutty::terminal::MouseAction::kButtonDown;
    stale.button = sutty::terminal::MouseButton::kLeft;
    stale.row = 10;
    stale.column = 30;
    ok &= CheckBool("stale.mouse.post", worker->PostMouse(stale, nullptr), true);

    sutty::terminal::KeyEvent invalid_key;
    invalid_key.key = static_cast<sutty::terminal::Key>(999);
    ok &= CheckBool("stale.key.post", worker->PostKey(invalid_key, nullptr),
                    true);

    // A valid event queued behind the stale ones proves the loop kept going.
    sutty::terminal::MouseEvent valid;
    valid.action = sutty::terminal::MouseAction::kButtonDown;
    valid.button = sutty::terminal::MouseButton::kLeft;
    valid.row = 1;
    valid.column = 2;
    ok &= CheckBool("stale.valid.post", worker->PostMouse(valid, nullptr), true);
    ok &= CheckBool("stale.valid.write", WaitUntil([state]() {
                         return state->Contains(std::string("write:\x1b[<0;3;2M"));
                     }),
                    true);

    ok &= CheckInt("stale.state", static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));
    ok &= CheckBool("stale.no_stale_write",
                    state->Contains(std::string("write:\x1b[<0;31;11M")), false);
    // AUD-14 follow-up: each dropped event is counted so the loss stays
    // observable instead of vanishing silently.
    ok &= CheckInt("stale.dropped_events",
                   static_cast<int>(worker->status().dropped_input_events), 2);
    ok &= CheckReason("stale.end_reason", worker->status().end_reason,
                      SessionEndReason::kNone);

    worker->RequestStop();
    ok &= CheckBool("stale.stopped", worker->WaitForStopped(kWaitMs), true);
    ok &= CheckReason("stale.stop_reason", worker->status().end_reason,
                      SessionEndReason::kUserStop);
    return ok;
}

bool TestQueueLimits()
{
    bool ok = true;

    {
        auto state = std::make_shared<FakeState>();
        state->block_connect = true;
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("queue.create", worker != nullptr, true);
        if (worker) {
            ok &= CheckBool("queue.start", worker->Start(nullptr), true);
            ok &= CheckBool("queue.connect_seen",
                            WaitUntil([state]() {
                                return state->Contains("connect");
                            }),
                            true);
            for (std::size_t index = 0;
                 index < sutty::session::kInputQueueMaxCommands; ++index) {
                ok &= CheckBool("queue.accept", worker->PostInput("a", nullptr),
                                true);
            }
            SessionError error;
            ok &= CheckBool("queue.full", worker->PostInput("a", &error), false);
            ok &= CheckCode("queue.full.code", error.code,
                            SessionErrorCode::kQueueFull);

            state->ReleaseConnect();
            ok &= CheckBool("queue.running",
                            WaitForState(*worker, SessionState::kRunning), true);
            ok &= CheckBool("queue.writes",
                            WaitUntil([state]() {
                                return state->CountPrefix("write:") == 1;
                            }, 5000),
                            true);
            ok &= CheckInt("queue.write_count",
                           static_cast<int>(state->CountPrefix("write:")),
                           1);
            // Consecutive queued byte input is coalesced into one write.
            ok &= CheckBool(
                "queue.write_content",
                state->Contains("write:" + std::string(
                    sutty::session::kInputQueueMaxCommands, 'a')),
                true);
            worker->RequestStop();
            ok &= CheckBool("queue.stopped", worker->WaitForStopped(kWaitMs),
                            true);
        }
    }

    {
        auto state = std::make_shared<FakeState>();
        state->block_connect = true;
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("bytes.create", worker != nullptr, true);
        if (worker) {
            ok &= CheckBool("bytes.start", worker->Start(nullptr), true);
            ok &= CheckBool("bytes.connect_seen",
                            WaitUntil([state]() {
                                return state->Contains("connect");
                            }),
                            true);
            const std::string large(sutty::session::kInputQueueMaxBytes, 'b');
            ok &= CheckBool("bytes.accept", worker->PostInput(large, nullptr),
                            true);
            SessionError error;
            ok &= CheckBool("bytes.full", worker->PostInput("c", &error), false);
            ok &= CheckCode("bytes.full.code", error.code,
                            SessionErrorCode::kQueueFull);
            state->ReleaseConnect();
            ok &= CheckBool("bytes.running",
                            WaitForState(*worker, SessionState::kRunning), true);
            ok &= CheckBool("bytes.write",
                            WaitUntil([state]() {
                                return state->CountPrefix("write:") == 1;
                            }, 5000),
                            true);
            worker->RequestStop();
            ok &= CheckBool("bytes.stopped", worker->WaitForStopped(kWaitMs),
                            true);
        }
    }
    return ok;
}

bool TestResize()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("resize.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial = worker->TakeLatestFrame();
    const std::uint64_t initial_generation =
        initial ? initial->generation : 0;

    SessionError error;
    ok &= CheckBool("resize.post", worker->PostResize(100, 40, &error), true);
    FrameSnapshotPtr resized = WaitForFrameSize(*worker, 40, 100);
    ok &= CheckBool("resize.frame", resized != nullptr, true);
    if (resized) {
        ok &= CheckBool("resize.generation",
                        resized->generation > initial_generation, true);
    }
    ok &= CheckBool("resize.remote", state->Contains("resize:100x40"), true);

    const std::size_t resize_count = state->CountPrefix("resize:");
    SessionError invalid_error;
    ok &= CheckBool("resize.zero", worker->PostResize(0, 24, &invalid_error),
                    false);
    ok &= CheckCode("resize.zero.code", invalid_error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckBool("resize.too_large",
                    worker->PostResize(10001, 24, &invalid_error), false);
    ok &= CheckCode("resize.too_large.code", invalid_error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckInt("resize.invalid_no_remote",
                   static_cast<int>(state->CountPrefix("resize:")),
                   static_cast<int>(resize_count));

    state->resize_ok.store(false);
    ok &= CheckBool("resize.fail_post", worker->PostResize(90, 30, &error),
                    true);
    FrameSnapshotPtr local_resize = WaitForFrameSize(*worker, 30, 90);
    ok &= CheckBool("resize.local_frame", local_resize != nullptr, true);
    ok &= CheckInt("resize.state", static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));
    ok &= CheckCode("resize.remote_error", worker->status().error.code,
                    SessionErrorCode::kSshFailure);

    worker->RequestStop();
    ok &= CheckBool("resize.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestModelResizeFailure()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("model_resize.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    // Consume the initial 80x24 frame so a later assertion can prove the
    // failed resize published no replacement at the requested size.
    (void)worker->TakeLatestFrame();

    // F-06 failure baseline: the fake SSH layer cannot make ScreenModel::Resize
    // fail, so the hook stands in for the real allocation failure.
    hooks.fail_terminal_resize.store(true);
    SessionError error;
    ok &= CheckBool("model_resize.post", worker->PostResize(90, 30, &error),
                    true);
    ok &= CheckBool("model_resize.failed",
                    WaitForState(*worker, SessionState::kFailed), true);

    const SessionStatus status = worker->status();
    ok &= CheckInt("model_resize.state", static_cast<int>(status.state),
                   static_cast<int>(SessionState::kFailed));
    ok &= CheckReason("model_resize.reason", status.end_reason,
                      SessionEndReason::kTerminalFailed);
    ok &= CheckCode("model_resize.code", status.error.code,
                    SessionErrorCode::kTerminalFailure);
    ok &= CheckInt("model_resize.terminal_code",
                   static_cast<int>(status.error.terminal_code),
                   static_cast<int>(
                       sutty::terminal::TerminalErrorCode::kAllocationFailure));
    const std::wstring end_text =
        sutty::session::BuildEndReasonText(status, 90, 30);
    ok &= CheckBool("model_resize.status_text",
                    end_text.find(L"terminal model error") !=
                            std::wstring::npos &&
                        end_text.find(L"read-only") != std::wstring::npos &&
                        end_text.find(L"grid=90x30") != std::wstring::npos,
                    true);

    // The failed local resize must not be forwarded to the remote, and it must
    // not publish a local frame claiming the new grid. The session ends so the
    // UI can surface an explicit failure instead of waiting on a frozen grid.
    ok &= CheckBool("model_resize.no_remote",
                    state->Contains("resize:90x30"), false);
    FrameSnapshotPtr post_failure = worker->TakeLatestFrame();
    ok &= CheckBool("model_resize.no_new_frame",
                    post_failure == nullptr ||
                        post_failure->screen.cols != 90 ||
                        post_failure->screen.rows != 30,
                    true);
    ok &= CheckBool("model_resize.stopped", worker->WaitForStopped(kWaitMs),
                    true);
    return ok;
}

bool TestScrollView()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("scroll.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial = worker->TakeLatestFrame();
    ok &= CheckBool("scroll.initial_frame", initial != nullptr, true);
    if (!initial) {
        return false;
    }
    ok &= CheckInt("scroll.initial_offset", initial->screen.scroll_offset, 0);
    ok &= CheckInt("scroll.initial_max", initial->scroll_max_offset, 0);

    PushNumberedLines(*state, 0, 40);
    FrameSnapshotPtr bottom = WaitForFrameText(*worker, L"line39");
    ok &= CheckBool("scroll.history_frame", bottom != nullptr, true);
    if (!bottom) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    ok &= CheckInt("scroll.bottom_offset", bottom->screen.scroll_offset, 0);
    ok &= CheckBool("scroll.history_max", bottom->scroll_max_offset > 0, true);
    ok &= CheckBool("scroll.bottom_line",
                    !bottom->screen.lines.empty(), true);
    if (bottom->screen.lines.empty()) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    const int max_at_bottom = bottom->scroll_max_offset;
    const std::uint64_t bottom_top_line = bottom->screen.lines[0].line_id;

    SessionError error;
    ok &= CheckBool("scroll.post_three", worker->PostScroll(3, &error), true);
    FrameSnapshotPtr scrolled = WaitForScrollOffset(*worker, 3);
    ok &= CheckBool("scroll.three_frame", scrolled != nullptr, true);
    std::uint64_t scrolled_top_line = 0;
    if (scrolled) {
        ok &= CheckInt("scroll.three_offset",
                       scrolled->screen.scroll_offset, 3);
        ok &= CheckInt("scroll.three_max",
                       scrolled->scroll_max_offset, max_at_bottom);
        ok &= CheckBool("scroll.three_line",
                        !scrolled->screen.lines.empty(), true);
        if (!scrolled->screen.lines.empty()) {
            scrolled_top_line = scrolled->screen.lines[0].line_id;
            ok &= CheckBool("scroll.three_top",
                            scrolled_top_line < bottom_top_line, true);
            ok &= CheckBool("scroll.three_text",
                            RowText(scrolled->screen, 0).find(L"line") !=
                                std::wstring::npos,
                            true);
        }
    }

    ok &= CheckBool("scroll.post_bottom", worker->PostScroll(0, &error), true);
    FrameSnapshotPtr bottom_again = WaitForScrollOffset(*worker, 0);
    ok &= CheckBool("scroll.bottom_frame", bottom_again != nullptr, true);
    if (bottom_again) {
        ok &= CheckInt("scroll.bottom_max",
                       bottom_again->scroll_max_offset, max_at_bottom);
        ok &= CheckBool("scroll.bottom_restored",
                        !bottom_again->screen.lines.empty() &&
                            bottom_again->screen.lines[0].line_id ==
                                bottom_top_line,
                        true);
    }

    SessionError invalid_error;
    ok &= CheckBool("scroll.negative",
                    worker->PostScroll(-1, &invalid_error), false);
    ok &= CheckCode("scroll.negative.code", invalid_error.code,
                    SessionErrorCode::kInvalidArgument);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    FrameSnapshotPtr invalid_frame = worker->TakeLatestFrame();
    ok &= CheckBool("scroll.negative_no_frame", invalid_frame == nullptr,
                    true);

    ok &= CheckBool("scroll.repost_three", worker->PostScroll(3, &error), true);
    scrolled = WaitForScrollOffset(*worker, 3);
    ok &= CheckBool("scroll.anchor_frame", scrolled != nullptr, true);
    if (scrolled && !scrolled->screen.lines.empty()) {
        const std::uint64_t anchor_top_line =
            scrolled->screen.lines[0].line_id;
        const int anchor_offset = scrolled->screen.scroll_offset;
        const std::uint64_t scrolled_generation = scrolled->generation;
        state->PushStdout("new0\r\nnew1\r\n");
        FrameSnapshotPtr anchored =
            WaitForFrameNewer(*worker, scrolled_generation);
        ok &= CheckBool("scroll.output_frame", anchored != nullptr, true);
        if (anchored) {
            ok &= CheckBool("scroll.output_moves",
                            anchored->screen.scroll_offset > anchor_offset,
                            true);
            ok &= CheckBool("scroll.output_anchor",
                            !anchored->screen.lines.empty() &&
                                anchored->screen.lines[0].line_id ==
                                    anchor_top_line,
                            true);
            ok &= CheckBool("scroll.output_max_grows",
                            anchored->scroll_max_offset > max_at_bottom,
                            true);
        }
    } else {
        ok &= CheckBool("scroll.output_anchor", false, true);
    }

    ok &= CheckBool("scroll.post_top", worker->PostScroll(1000000, &error),
                    true);
    FrameSnapshotPtr at_top = WaitForFrameIf(
        *worker, [](const FrameSnapshot& frame) {
            return frame.scroll_max_offset > 0 &&
                   frame.screen.scroll_offset == frame.scroll_max_offset;
        });
    ok &= CheckBool("scroll.top_frame", at_top != nullptr, true);
    if (at_top) {
        ok &= CheckInt("scroll.top_offset", at_top->screen.scroll_offset,
                       at_top->scroll_max_offset);
        const std::uint64_t top_generation = at_top->generation;
        state->PushStdout("top-new\r\n");
        FrameSnapshotPtr clamped = WaitForFrameNewer(*worker, top_generation);
        ok &= CheckBool("scroll.top_clamped_frame", clamped != nullptr, true);
        if (clamped) {
            ok &= CheckInt("scroll.top_clamped_offset",
                           clamped->screen.scroll_offset,
                           clamped->scroll_max_offset);
        }
    }

    SessionError resize_error;
    ok &= CheckBool("scroll.resize_post",
                    worker->PostResize(100, 40, &resize_error), true);
    FrameSnapshotPtr resized = WaitForFrameSize(*worker, 40, 100);
    ok &= CheckBool("scroll.resize_frame", resized != nullptr, true);
    if (resized) {
        ok &= CheckBool("scroll.resize_range",
                        resized->screen.scroll_offset >= 0 &&
                            resized->screen.scroll_offset <=
                                resized->scroll_max_offset,
                        true);
    }

    worker->RequestStop();
    ok &= CheckBool("scroll.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestSearchAndReveal()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("search.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    PushNumberedLines(*state, 0, 40);
    FrameSnapshotPtr bottom = WaitForFrameText(*worker, L"line39");
    ok &= CheckBool("search.bottom_frame", bottom != nullptr, true);
    if (!bottom) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }

    SessionError error;
    std::uint64_t request_id = 0;
    ok &= CheckBool("search.post",
                    worker->PostSearch(L"line10", &request_id, &error), true);
    ok &= CheckBool("search.post.error", error.ok(), true);
    ok &= CheckBool("search.post.id", request_id != 0, true);
    SearchResultPtr result = WaitForSearchResult(*worker, request_id);
    ok &= CheckBool("search.result", result != nullptr, true);
    if (!result) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    ok &= CheckBool("search.result.error", result->error.ok(), true);
    ok &= CheckInt("search.result.total",
                   static_cast<int>(result->search.total_matches), 1);
    ok &= CheckInt("search.result.size",
                   static_cast<int>(result->search.matches.size()), 1);
    ok &= CheckBool("search.result.notify", observer.search_count() > 0, true);
    const std::uint64_t target_line =
        result->search.matches.empty() ? 0 : result->search.matches[0].line_id;
    ok &= CheckBool("search.result.line", target_line != 0, true);

    // R-06: a failed SearchResult allocation must publish a failure id once,
    // clear pending, and the next query must still work.
    std::uint64_t alloc_fail_id = 0;
    hooks.fail_next_search_publish.store(true);
    ok &= CheckBool("search.alloc.post",
                    worker->PostSearch(L"line10", &alloc_fail_id, &error),
                    true);
    std::uint64_t observed_fail_id = 0;
    const bool alloc_failure_observed = WaitUntil(
        [&worker, &observed_fail_id]() {
            return worker->TakeSearchFailure(&observed_fail_id);
        }, kWaitMs);
    ok &= CheckBool("search.alloc.observed", alloc_failure_observed, true);
    ok &= CheckBool("search.alloc.id",
                    observed_fail_id == alloc_fail_id, true);
    ok &= CheckBool("search.alloc.no_result",
                    worker->TakeSearchResult() == nullptr, true);

    std::uint64_t recovery_id = 0;
    ok &= CheckBool("search.recovery.post",
                    worker->PostSearch(L"line39", &recovery_id, &error),
                    true);
    result = WaitForSearchResult(*worker, recovery_id);
    ok &= CheckBool("search.recovery.result", result != nullptr, true);
    if (result) {
        ok &= CheckInt("search.recovery.total",
                       static_cast<int>(result->search.total_matches), 1);
    }

    std::uint64_t first_id = 0;
    std::uint64_t second_id = 0;
    ok &= CheckBool("search.latest.first",
                    worker->PostSearch(L"line05", &first_id, &error), true);
    ok &= CheckBool("search.latest.second",
                    worker->PostSearch(L"line39", &second_id, &error), true);
    ok &= CheckBool("search.latest.order", second_id > first_id, true);
    result = WaitForSearchResult(*worker, second_id);
    ok &= CheckBool("search.latest.result", result != nullptr, true);
    if (result) {
        ok &= CheckBool("search.latest.request",
                        result->request_id == second_id, true);
        ok &= CheckInt("search.latest.total",
                       static_cast<int>(result->search.total_matches), 1);
    }

    // R-08: a page offset is carried through the worker result so the UI can
    // navigate past its first 1,000 cached matches.
    std::uint64_t page_id = 0;
    ok &= CheckBool("search.page.post",
                    worker->PostSearch(L"line", 2, &page_id, &error), true);
    result = WaitForSearchResult(*worker, page_id);
    ok &= CheckBool("search.page.result", result != nullptr, true);
    if (result) {
        ok &= CheckInt("search.page.offset",
                       static_cast<int>(result->match_offset), 2);
        ok &= CheckBool("search.page.total",
                        result->search.total_matches >= 3, true);
        ok &= CheckInt("search.page.size",
                       static_cast<int>(result->search.matches.size()),
                       static_cast<int>(result->search.total_matches - 2));
    }

    state->PushStdout("\x1b[?1049h");
    FrameSnapshotPtr alt = WaitForFrameIf(
        *worker, [](const FrameSnapshot& frame) {
            return frame.screen.alt_screen;
        });
    ok &= CheckBool("search.alt.frame", alt != nullptr, true);
    std::uint64_t alt_id = 0;
    ok &= CheckBool("search.alt.post",
                    worker->PostSearch(L"line10", &alt_id, &error), true);
    SearchResultPtr alt_result = WaitForSearchResult(*worker, alt_id);
    ok &= CheckBool("search.alt.result", alt_result != nullptr, true);
    if (alt_result) {
        ok &= CheckCode("search.alt.code", alt_result->error.code,
                        SessionErrorCode::kInvalidArgument);
        ok &= CheckInt("search.alt.total",
                       static_cast<int>(alt_result->search.total_matches), 0);
    }
    SessionError reveal_error;
    ok &= CheckBool("reveal.alt.reject",
                    worker->PostRevealLine(target_line, 3, &reveal_error),
                    false);
    ok &= CheckCode("reveal.alt.code", reveal_error.code,
                    SessionErrorCode::kInvalidArgument);

    state->PushStdout("\x1b[?1049l");
    ok &= CheckBool("search.leave_alt",
                    WaitForFrameIf(*worker,
                                   [](const FrameSnapshot& frame) {
                                       return !frame.screen.alt_screen;
                                   }) != nullptr,
                    true);

    // d-4/c-4: a queued reveal that fails against the current model must
    // publish an asynchronous result instead of leaving the UI stuck.
    (void)worker->TakeLatestFrame();
    const int reveal_notifications_before = observer.reveal_count();
    std::uint64_t failed_reveal_id = 0;
    hooks.fail_next_reveal.store(true);
    ok &= CheckBool("reveal.evicted.post",
                    worker->PostRevealLine(target_line, 3, &reveal_error,
                                           &failed_reveal_id),
                    true);
    ok &= CheckBool("reveal.evicted.id", failed_reveal_id != 0, true);
    RevealResult failed_reveal =
        WaitForRevealResult(*worker, failed_reveal_id);
    ok &= CheckBool("reveal.evicted.result",
                    failed_reveal.request_id == failed_reveal_id, true);
    ok &= CheckBool("reveal.evicted.ok", failed_reveal.ok, false);
    ok &= CheckInt("reveal.evicted.line",
                   static_cast<int>(failed_reveal.line_id),
                   static_cast<int>(target_line));
    ok &= CheckCode("reveal.evicted.code", failed_reveal.error.code,
                    SessionErrorCode::kTerminalFailure);
    ok &= CheckBool(
        "reveal.evicted.terminal_code",
        failed_reveal.error.terminal_code ==
            TerminalErrorCode::kInvalidArgument,
        true);
    ok &= CheckBool("reveal.evicted.no_frame",
                    worker->TakeLatestFrame() == nullptr, true);
    ok &= CheckBool("reveal.evicted.notified",
                    observer.reveal_count() > reveal_notifications_before,
                    true);

    std::uint64_t reveal_request_id = 0;
    ok &= CheckBool("reveal.history.post",
                    worker->PostRevealLine(target_line, 3, &reveal_error,
                                           &reveal_request_id),
                    true);
    RevealResult history_result =
        WaitForRevealResult(*worker, reveal_request_id);
    ok &= CheckBool("reveal.history.result",
                    history_result.request_id == reveal_request_id, true);
    ok &= CheckBool("reveal.history.result.ok", history_result.ok, true);
    ok &= CheckBool("reveal.history.result.offset",
                    history_result.top_offset > 0, true);
    FrameSnapshotPtr revealed =
        WaitForLineAtRow(*worker, target_line, 3);
    ok &= CheckBool("reveal.history.frame", revealed != nullptr, true);
    if (revealed) {
        ok &= CheckBool("reveal.history.offset",
                        revealed->screen.scroll_offset > 0, true);
    }

    const std::uint64_t live_line =
        bottom->screen.lines.empty() ? 0 : bottom->screen.lines.back().line_id;
    ok &= CheckBool("reveal.live.post",
                    worker->PostRevealLine(live_line, 3, &reveal_error),
                    true);
    FrameSnapshotPtr live_revealed =
        WaitForLineAtRow(*worker, live_line,
                         bottom->screen.rows - 1);
    ok &= CheckBool("reveal.live.frame", live_revealed != nullptr, true);
    if (live_revealed) {
        ok &= CheckInt("reveal.live.offset",
                       live_revealed->screen.scroll_offset, 0);
    }

    ok &= CheckBool("reveal.notfound.post",
                    worker->PostRevealLine(999999, 3, &reveal_error), false);
    ok &= CheckCode("reveal.notfound.code", reveal_error.code,
                    SessionErrorCode::kInvalidArgument);

    std::uint64_t bad_id = 123;
    ok &= CheckBool("search.empty",
                    worker->PostSearch(L"", &bad_id, &error), false);
    ok &= CheckCode("search.empty.code", error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckInt("search.empty.id", static_cast<int>(bad_id), 0);
    const std::wstring overlong_query(257, L'a');
    ok &= CheckBool("search.overlong",
                    worker->PostSearch(overlong_query, &bad_id, &error), false);
    ok &= CheckCode("search.overlong.code", error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckBool("reveal.zero.reject",
                    worker->PostRevealLine(0, 0, &reveal_error), false);
    ok &= CheckCode("reveal.zero.code", reveal_error.code,
                    SessionErrorCode::kInvalidArgument);

    std::uint64_t stop_id = 0;
    ok &= CheckBool("search.stop.post",
                    worker->PostSearch(L"line39", &stop_id, &error), true);
    worker->RequestStop();
    ok &= CheckBool("search.stop.wait", worker->WaitForStopped(kWaitMs), true);
    ok &= CheckBool("search.stop.result",
                    worker->TakeSearchResult() == nullptr, true);
    ok &= CheckBool("search.stop.reject",
                    worker->PostSearch(L"line39", &bad_id, &error), false);
    ok &= CheckCode("search.stop.code", error.code,
                    SessionErrorCode::kStopped);
    ok &= CheckBool("search.stop.empty_id", bad_id == 0, true);
    ok &= CheckBool("reveal.stop.reject",
                    worker->PostRevealLine(999999, 0, &reveal_error), false);
    ok &= CheckCode("reveal.stop.code", reveal_error.code,
                    SessionErrorCode::kStopped);
    return ok;
}

bool TestRemoteHistory()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    state->block_connect = true;
    RecordingObserver observer;
    SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("history.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError error;
    std::uint64_t request_id = 0;
    ok &= CheckBool("history.idle.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    false);
    ok &= CheckCode("history.idle.code", error.code,
                    SessionErrorCode::kNotInitialized);
    ok &= CheckBool("history.idle.id", request_id == 0, true);
    ok &= CheckBool("history.null.post",
                    worker->PostRemoteHistoryRequest(nullptr, &error), false);
    ok &= CheckCode("history.null.code", error.code,
                    SessionErrorCode::kInvalidArgument);

    ok &= CheckBool("history.start", worker->Start(&error), true);
    ok &= CheckBool("history.connect.blocked",
                    WaitUntil([&state]() {
                        return state->Contains("connect");
                    }),
                    true);

    // Starting is not a valid remote-history state.
    request_id = 0;
    ok &= CheckBool("history.starting.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    false);
    ok &= CheckCode("history.starting.code", error.code,
                    SessionErrorCode::kBusy);
    ok &= CheckBool("history.starting.id", request_id == 0, true);

    state->ReleaseConnect();
    ok &= CheckBool("history.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (!ok) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }

    state->SetHistoryExecResponse(
        "sutty-history-v1:bash\ngit status\nls -la\n");
    request_id = 0;
    ok &= CheckBool("history.bash.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    true);
    ok &= CheckCode("history.bash.error", error.code,
                    SessionErrorCode::kNone);
    ok &= CheckBool("history.bash.id", request_id != 0, true);
    RemoteHistoryResult result =
        WaitForRemoteHistoryResult(*worker, request_id);
    ok &= CheckBool("history.bash.result", result.ok, true);
    ok &= CheckBool("history.bash.request", result.request_id == request_id,
                    true);
    ok &= CheckBool("history.bash.shell",
                    result.shell == RemoteHistoryShell::kBash, true);
    ok &= CheckString("history.bash.raw", result.raw,
                      "git status\nls -la\n");
    ok &= CheckBool("history.bash.truncated", result.truncated, false);
    // AUD-82: the history exec must carry its explicit bounded timeout, not
    // the legacy 3000 ms default that froze the worker loop.
    ok &= CheckBool("history.bash.timeout_bounded",
                    state->HistoryExecLastTimeoutMs() ==
                        sutty::session::kRemoteHistoryQueryTimeoutMs,
                    true);
    ok &= CheckBool("history.bash.notify",
                    observer.history_count() > 0, true);
    const std::string command = state->HistoryExecLastCommand();
    ok &= CheckBool("history.bash.command_sh",
                    command.find("/bin/sh -c") != std::string::npos, true);
    ok &= CheckBool("history.bash.command_hist",
                    command.find("HISTFILE") != std::string::npos, true);
    ok &= CheckBool("history.bash.command_cap",
                    command.find("tail -n 2000") != std::string::npos &&
                        command.find("tail -c 262144") != std::string::npos,
                    true);

    state->SetHistoryExecResponse("sutty-history-v1:unsupported\n");
    request_id = 0;
    ok &= CheckBool("history.unsupported.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    true);
    result = WaitForRemoteHistoryResult(*worker, request_id);
    ok &= CheckBool("history.unsupported.result", result.ok, true);
    ok &= CheckBool("history.unsupported.shell",
                    result.shell == RemoteHistoryShell::kUnsupported, true);
    ok &= CheckString("history.unsupported.raw", result.raw, "");
    ok &= CheckBool("history.unsupported.truncated", result.truncated, false);

    state->SetHistoryExecResponse("garbage\n");
    request_id = 0;
    ok &= CheckBool("history.malformed.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    true);
    result = WaitForRemoteHistoryResult(*worker, request_id);
    ok &= CheckBool("history.malformed.ok", result.ok, false);
    ok &= CheckCode("history.malformed.code", result.error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckBool("history.malformed.shell",
                    result.shell == RemoteHistoryShell::kUnknown, true);
    ok &= CheckString("history.malformed.raw", result.raw, "");
    ok &= CheckBool("history.malformed.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    state->SetHistoryExecResponse("", false);
    request_id = 0;
    ok &= CheckBool("history.exec_fail.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    true);
    result = WaitForRemoteHistoryResult(*worker, request_id);
    ok &= CheckBool("history.exec_fail.ok", result.ok, false);
    ok &= CheckCode("history.exec_fail.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckBool("history.exec_fail.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    std::string oversized = "sutty-history-v1:bash\n";
    oversized.append(300000u, 'a');
    state->SetHistoryExecResponse(oversized);
    request_id = 0;
    ok &= CheckBool("history.cap.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    true);
    result = WaitForRemoteHistoryResult(*worker, request_id);
    ok &= CheckBool("history.cap.ok", result.ok, true);
    ok &= CheckBool("history.cap.truncated", result.truncated, true);
    ok &= CheckBool("history.cap.size",
                    result.raw.size() ==
                        sutty::session::kRemoteHistoryMaxBytes,
                    true);
    ok &= CheckBool("history.cap.shell",
                    result.shell == RemoteHistoryShell::kBash, true);

    // Latest-wins: a second request posted while the first exec is blocked
    // must replace it; the stale first result is never delivered.
    state->SetBlockHistoryExec(true);
    state->SetHistoryExecResponse("sutty-history-v1:bash\nfirst\n");
    std::uint64_t first_id = 0;
    std::uint64_t second_id = 0;
    ok &= CheckBool("history.latest.first.post",
                    worker->PostRemoteHistoryRequest(&first_id, &error),
                    true);
    ok &= CheckBool("history.latest.first.started",
                    WaitUntil([&state]() {
                        return state->HistoryExecStarted();
                    }),
                    true);
    state->SetHistoryExecResponse("sutty-history-v1:zsh\nsecond\n");
    ok &= CheckBool("history.latest.second.post",
                    worker->PostRemoteHistoryRequest(&second_id, &error),
                    true);
    ok &= CheckBool("history.latest.order", second_id > first_id, true);
    state->ReleaseHistoryExec();
    result = WaitForRemoteHistoryResult(*worker, second_id);
    ok &= CheckBool("history.latest.ok", result.ok, true);
    ok &= CheckBool("history.latest.request",
                    result.request_id == second_id, true);
    ok &= CheckBool("history.latest.shell",
                    result.shell == RemoteHistoryShell::kZsh, true);
    ok &= CheckString("history.latest.raw", result.raw, "second\n");
    ok &= CheckInt("history.latest.exec_calls",
                   state->HistoryExecCalls() >= 2 ? 2 : 1, 2);
    RemoteHistoryResult extra;
    ok &= CheckBool("history.latest.no_stale",
                    worker->TakeRemoteHistoryResult(&extra), false);
    state->SetBlockHistoryExec(false);

    worker->RequestStop();
    ok &= CheckBool("history.stop.wait",
                    worker->WaitForStopped(kWaitMs), true);
    request_id = 0;
    ok &= CheckBool("history.stop.post",
                    worker->PostRemoteHistoryRequest(&request_id, &error),
                    false);
    ok &= CheckCode("history.stop.code", error.code,
                    SessionErrorCode::kStopped);
    ok &= CheckBool("history.stop.id", request_id == 0, true);
    return ok;
}

bool TestTmuxStateParser()
{
    bool ok = true;
    using namespace sutty::session;
    ok &= CheckInt("tmux.const.interval", static_cast<int>(kTmuxProbeIntervalMs),
                   500);
    ok &= CheckInt("tmux.const.timeout", static_cast<int>(kTmuxProbeTimeoutMs),
                   1000);
    ok &= CheckInt("tmux.const.fresh", static_cast<int>(kTmuxProbeFreshMs),
                   1600);
    ok &= CheckInt("tmux.const.submit_delay",
                   static_cast<int>(kTmuxSubmitProbeDelayMs), 200);
    ok &= CheckInt("tmux.const.max_bytes",
                   static_cast<int>(kTmuxProbeMaxBytes), 8192);

    const std::string command = BuildTmuxStateQueryCommand();
    ok &= CheckBool("tmux.command.sh_prefix",
                    command.rfind("/bin/sh -c '", 0) == 0, true);
    ok &= CheckBool("tmux.command.sh_suffix",
                    !command.empty() && command.back() == '\'', true);
    ok &= CheckInt("tmux.command.single_quote_count",
                   static_cast<int>(
                       std::count(command.begin(), command.end(), '\'')),
                   2);
    ok &= CheckBool("tmux.command.tmux_path",
                    command.find("command -v tmux") != std::string::npos, true);
    ok &= CheckBool("tmux.command.unset_env",
                    command.find("unset TMUX TMUX_PANE") !=
                        std::string::npos,
                    true);
    ok &= CheckBool("tmux.command.list_clients",
                    command.find("tmux list-clients -F") != std::string::npos,
                    true);
    ok &= CheckBool("tmux.command.fields",
                    command.find("#{pane_id}") != std::string::npos &&
                        command.find("#{pane_current_command}") !=
                            std::string::npos &&
                        command.find("#{pane_current_path}") !=
                            std::string::npos &&
                        command.find("#{pane_in_mode}") != std::string::npos &&
                        command.find("#{pane_dead}") != std::string::npos,
                    true);
    ok &= CheckBool("tmux.command.exit_codes",
                    command.find("exit 127") != std::string::npos &&
                        command.find("exit 1") != std::string::npos &&
                        command.find("exit 2") != std::string::npos &&
                        command.find("exit 3") != std::string::npos,
                    true);

    TmuxStateResult result;
    ok &= CheckBool("tmux.parse.null",
                    ParseTmuxStateOutput("%0\tbash\t/tmp\t0\t0\n", nullptr),
                    false);
    ok &= CheckBool("tmux.parse.valid",
                    ParseTmuxStateOutput("%0\tbash\t/tmp\t0\t0\n", &result),
                    true);
    ok &= CheckBool("tmux.parse.valid.ok", result.ok, true);
    ok &= CheckInt("tmux.parse.valid.clients",
                   static_cast<int>(result.client_count), 1);
    ok &= CheckString("tmux.parse.valid.id", result.pane_id, "%0");
    ok &= CheckString("tmux.parse.valid.command",
                      result.pane_current_command, "bash");
    ok &= CheckString("tmux.parse.valid.path", result.pane_current_path,
                      "/tmp");
    ok &= CheckBool("tmux.parse.valid.in_mode", result.pane_in_mode, false);
    ok &= CheckBool("tmux.parse.valid.dead", result.pane_dead, false);
    ok &= CheckCode("tmux.parse.valid.error", result.error.code,
                    SessionErrorCode::kNone);

    result = TmuxStateResult{};
    ok &= CheckBool("tmux.parse.crlf_flags",
                    ParseTmuxStateOutput(
                        "%12\tvim\t/a b/\xe4\xb8\xad\xe6\x96\x87|\t1\t1\r\n",
                        &result),
                    true);
    ok &= CheckString("tmux.parse.crlf.id", result.pane_id, "%12");
    ok &= CheckString("tmux.parse.crlf.command",
                      result.pane_current_command, "vim");
    ok &= CheckString("tmux.parse.crlf.path", result.pane_current_path,
                      "/a b/\xe4\xb8\xad\xe6\x96\x87|");
    ok &= CheckBool("tmux.parse.crlf.in_mode", result.pane_in_mode, true);
    ok &= CheckBool("tmux.parse.crlf.dead", result.pane_dead, true);

    result = TmuxStateResult{};
    ok &= CheckBool("tmux.parse.path_tab",
                    ParseTmuxStateOutput("%3\tbash\t/tmp/a\tb\t0\t0\n",
                                         &result),
                    true);
    ok &= CheckString("tmux.parse.path_tab.path", result.pane_current_path,
                      "/tmp/a\tb");

    result = TmuxStateResult{};
    ok &= CheckBool("tmux.parse.empty_path",
                    ParseTmuxStateOutput("%5\tsh\t\t0\t1\n", &result), true);
    ok &= CheckString("tmux.parse.empty_path.path", result.pane_current_path,
                      "");
    ok &= CheckBool("tmux.parse.empty_path.dead", result.pane_dead, true);

    TmuxStateResult unchanged;
    unchanged.request_id = 77;
    unchanged.ok = true;
    unchanged.client_count = 1;
    unchanged.pane_id = "%9";
    unchanged.error.code = SessionErrorCode::kBusy;
    ok &= CheckBool("tmux.parse.failure.no_mutation",
                    ParseTmuxStateOutput("garbage\n", &unchanged), false);
    ok &= CheckBool("tmux.parse.failure.keep_id",
                    unchanged.request_id == 77 &&
                        unchanged.ok && unchanged.client_count == 1 &&
                        unchanged.pane_id == "%9" &&
                        unchanged.error.code == SessionErrorCode::kBusy,
                    true);

    std::string control_command = "%0\tba";
    control_command.push_back('\x01');
    control_command += "sh\t/tmp\t0\t0\n";
    std::string oversized = "%0\tbash\t";
    oversized.append(kTmuxProbeMaxBytes, 'a');
    oversized += "\t0\t0\n";
    const std::string invalid_cases[] = {
        "",
        "%0\tbash\t/tmp\t0\t0",
        "\n",
        "%0\tbash\t/tmp\t0\t0\n\n",
        "%0\tbash\t/tmp\n\t0\t0\n",
        "%0\tbash\t/tmp\rx\t0\t0\n",
        "%0\tbash\t/tmp\t0\n",
        "\tbash\t/tmp\t0\t0\n",
        "%\tbash\t/tmp\t0\t0\n",
        "%1a\tbash\t/tmp\t0\t0\n",
        "0\tbash\t/tmp\t0\t0\n",
        "%0\tbash\t/tmp\t2\t0\n",
        "%0\tbash\t/tmp\t\t0\n",
        "%0\tbash\t/tmp\t0\t\n",
        "%0\tbash\t/tmp\t0\tyes\n",
        control_command,
        oversized,
    };
    int invalid_index = 0;
    for (const std::string& payload : invalid_cases) {
        const std::string label =
            "tmux.parse.invalid." + std::to_string(invalid_index++);
        result = TmuxStateResult{};
        ok &= CheckBool(label.c_str(),
                        ParseTmuxStateOutput(payload, &result), false);
    }
    return ok;
}

bool TestTmuxStateProbe()
{
    bool ok = true;
    using namespace sutty::session;
    auto state = std::make_shared<FakeState>();
    state->block_connect = true;
    RecordingObserver observer;
    SessionWorkerTestHooks hooks;
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("tmux.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError error;
    std::uint64_t request_id = 99;
    ok &= CheckBool("tmux.idle.post",
                    worker->PostTmuxStateRequest(&request_id, &error), false);
    ok &= CheckCode("tmux.idle.code", error.code,
                    SessionErrorCode::kNotInitialized);
    ok &= CheckBool("tmux.idle.id", request_id == 0, true);
    ok &= CheckBool("tmux.null.post",
                    worker->PostTmuxStateRequest(nullptr, &error), false);
    ok &= CheckCode("tmux.null.code", error.code,
                    SessionErrorCode::kInvalidArgument);

    ok &= CheckBool("tmux.start", worker->Start(&error), true);
    ok &= CheckBool("tmux.connect.blocked",
                    WaitUntil([&state]() {
                        return state->Contains("connect");
                    }),
                    true);
    request_id = 0;
    ok &= CheckBool("tmux.starting.post",
                    worker->PostTmuxStateRequest(&request_id, &error), false);
    ok &= CheckCode("tmux.starting.code", error.code,
                    SessionErrorCode::kBusy);
    ok &= CheckBool("tmux.starting.id", request_id == 0, true);

    state->ReleaseConnect();
    ok &= CheckBool("tmux.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (!ok) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }

    state->SetTmuxExecResponse("%0\tbash\t/tmp\t0\t0\n");
    request_id = 0;
    ok &= CheckBool("tmux.valid.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    ok &= CheckCode("tmux.valid.error", error.code,
                    SessionErrorCode::kNone);
    ok &= CheckBool("tmux.valid.id", request_id != 0, true);
    TmuxStateResult result =
        WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.valid.result", result.ok, true);
    ok &= CheckBool("tmux.valid.request", result.request_id == request_id,
                    true);
    ok &= CheckInt("tmux.valid.clients",
                   static_cast<int>(result.client_count), 1);
    ok &= CheckString("tmux.valid.pane", result.pane_id, "%0");
    ok &= CheckString("tmux.valid.command", result.pane_current_command,
                      "bash");
    ok &= CheckString("tmux.valid.path", result.pane_current_path, "/tmp");
    ok &= CheckBool("tmux.valid.notify", observer.tmux_count() > 0, true);
    ok &= CheckInt("tmux.valid.timeout",
                   static_cast<int>(state->TmuxExecLastTimeoutMs()),
                   static_cast<int>(kTmuxProbeTimeoutMs));
    ok &= CheckBool("tmux.valid.max_bytes",
                    state->TmuxExecLastMaxOutputBytes() ==
                        kTmuxProbeMaxBytes,
                    true);
    ok &= CheckString("tmux.valid.exact_command",
                      state->TmuxExecLastCommand(),
                      BuildTmuxStateQueryCommand());

    // Non-zero probe statuses (no tmux, no client, no server, multi-client)
    // and malformed/truncated/exec-failed responses all fail closed without
    // disturbing the interactive session.
    state->SetTmuxExecResponse("", true, false, false, 127);
    request_id = 0;
    ok &= CheckBool("tmux.status.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.status.ok", result.ok, false);
    ok &= CheckCode("tmux.status.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckInt("tmux.status.clients",
                   static_cast<int>(result.client_count), 0);

    state->SetTmuxExecResponse("%0\tbash\t/tmp\t0\t0\n", true, true);
    request_id = 0;
    ok &= CheckBool("tmux.truncated.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.truncated.ok", result.ok, false);
    ok &= CheckCode("tmux.truncated.code", result.error.code,
                    SessionErrorCode::kInvalidArgument);

    state->SetTmuxExecResponse("garbage\n");
    request_id = 0;
    ok &= CheckBool("tmux.malformed.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.malformed.ok", result.ok, false);
    ok &= CheckCode("tmux.malformed.code", result.error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckString("tmux.malformed.pane", result.pane_id, "");

    state->SetTmuxExecResponse("", false, false, true);
    request_id = 0;
    ok &= CheckBool("tmux.exec_fail.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.exec_fail.ok", result.ok, false);
    ok &= CheckCode("tmux.exec_fail.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckBool("tmux.exec_fail.timeout", result.error.ssh_code == 1460,
                    true);
    ok &= CheckBool("tmux.exec_fail.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    // Latest-wins: a second request posted while the first exec is blocked
    // replaces it; the stale first result is never delivered.
    state->SetBlockTmuxExec(true);
    state->SetTmuxExecResponse("%1\tbash\t/first\t0\t0\n");
    std::uint64_t first_id = 0;
    std::uint64_t second_id = 0;
    ok &= CheckBool("tmux.latest.first.post",
                    worker->PostTmuxStateRequest(&first_id, &error), true);
    ok &= CheckBool("tmux.latest.first.started",
                    WaitUntil([&state]() {
                        return state->TmuxExecStarted();
                    }),
                    true);
    state->SetTmuxExecResponse("%2\tzsh\t/second\t1\t1\n");
    ok &= CheckBool("tmux.latest.second.post",
                    worker->PostTmuxStateRequest(&second_id, &error), true);
    ok &= CheckBool("tmux.latest.order", second_id > first_id, true);
    state->ReleaseTmuxExec();
    result = WaitForTmuxStateResult(*worker, second_id);
    ok &= CheckBool("tmux.latest.ok", result.ok, true);
    ok &= CheckBool("tmux.latest.request", result.request_id == second_id,
                    true);
    ok &= CheckString("tmux.latest.pane", result.pane_id, "%2");
    ok &= CheckString("tmux.latest.command", result.pane_current_command,
                      "zsh");
    ok &= CheckString("tmux.latest.path", result.pane_current_path,
                      "/second");
    ok &= CheckBool("tmux.latest.in_mode", result.pane_in_mode, true);
    ok &= CheckBool("tmux.latest.dead", result.pane_dead, true);
    ok &= CheckInt("tmux.latest.exec_calls",
                   state->TmuxExecCalls() >= 2 ? 2 : 1, 2);
    int tmux_calls = state->TmuxExecCalls();
    TmuxStateResult extra;
    ok &= CheckBool("tmux.latest.no_stale",
                    worker->TakeTmuxStateResult(&extra), false);
    state->SetBlockTmuxExec(false);

    // Separate slot: a tmux probe does not overwrite an unconsumed history
    // result, and the probe does not preempt a blocked history exec.
    state->SetHistoryExecResponse("sutty-history-v1:bash\nhistory-line\n");
    std::uint64_t history_id = 0;
    ok &= CheckBool("tmux.slot.history.post",
                    worker->PostRemoteHistoryRequest(&history_id, &error),
                    true);
    ok &= CheckBool("tmux.slot.history.done",
                    WaitUntil([&state]() {
                        return state->HistoryExecCalls() >= 1;
                    }),
                    true);
    state->SetTmuxExecResponse("%3\tbash\t/after-history\t0\t0\n");
    request_id = 0;
    ok &= CheckBool("tmux.slot.probe.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.slot.probe.ok", result.ok, true);
    RemoteHistoryResult history_result;
    ok &= CheckBool("tmux.slot.history.result",
                    worker->TakeRemoteHistoryResult(&history_result), true);
    ok &= CheckBool("tmux.slot.history.id",
                    history_result.request_id == history_id, true);
    ok &= CheckString("tmux.slot.history.raw", history_result.raw,
                      "history-line\n");
    ok &= CheckInt("tmux.slot.probe.calls",
                   state->TmuxExecCalls() - tmux_calls, 1);

    state->SetBlockHistoryExec(true);
    state->SetHistoryExecResponse("sutty-history-v1:bash\nblocked\n");
    const int history_calls_before = state->HistoryExecCalls();
    history_id = 0;
    ok &= CheckBool("tmux.yield.history.post",
                    worker->PostRemoteHistoryRequest(&history_id, &error),
                    true);
    ok &= CheckBool("tmux.yield.history.started",
                    WaitUntil([&state, history_calls_before]() {
                        return state->HistoryExecCalls() >
                                   history_calls_before &&
                               state->HistoryExecStarted();
                    }),
                    true);
    tmux_calls = state->TmuxExecCalls();
    request_id = 0;
    ok &= CheckBool("tmux.yield.probe.post",
                    worker->PostTmuxStateRequest(&request_id, &error), true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("tmux.yield.no_preempt", state->TmuxExecCalls(),
                   tmux_calls);
    state->ReleaseHistoryExec();
    result = WaitForTmuxStateResult(*worker, request_id);
    ok &= CheckBool("tmux.yield.probe.ok", result.ok, true);
    ok &= CheckBool("tmux.yield.history.result",
                    WaitForRemoteHistoryResult(*worker, history_id).ok, true);
    state->SetBlockHistoryExec(false);

    worker->RequestStop();
    ok &= CheckBool("tmux.stop.wait", worker->WaitForStopped(kWaitMs), true);
    request_id = 0;
    ok &= CheckBool("tmux.stop.post",
                    worker->PostTmuxStateRequest(&request_id, &error), false);
    ok &= CheckCode("tmux.stop.code", error.code, SessionErrorCode::kStopped);
    ok &= CheckBool("tmux.stop.id", request_id == 0, true);
    ok &= CheckBool("tmux.stop.no_result",
                    worker->TakeTmuxStateResult(&extra), false);

    // Probe yields while a debounced cd query is still pending, then runs
    // after the cd query completes.
    auto debounce_state = std::make_shared<FakeState>();
    RecordingObserver debounce_observer;
    SessionWorkerTestHooks debounce_hooks;
    debounce_hooks.cd_prediction_debounce_ms.store(10000);
    auto debounce_worker =
        MakeWorker(debounce_state, &debounce_observer, &debounce_hooks);
    ok &= CheckBool("tmux.debounce.create", debounce_worker != nullptr, true);
    if (debounce_worker && debounce_worker->Start(nullptr) &&
        WaitForState(*debounce_worker, SessionState::kRunning)) {
        debounce_state->SetCdExecResponse("dirA/\n");
        debounce_state->SetTmuxExecResponse("%4\tbash\t/tmp\t0\t0\n");
        CdDirectoryQuery query;
        query.root = CdDirectoryQueryRoot::kAbsolute;
        query.directory = "/tmp";
        std::uint64_t cd_id = 0;
        ok &= CheckBool("tmux.debounce.cd.post",
                        debounce_worker->PostCdDirectoryRequest(
                            query, &cd_id, &error),
                        true);
        std::uint64_t tmux_id = 0;
        ok &= CheckBool("tmux.debounce.probe.post",
                        debounce_worker->PostTmuxStateRequest(&tmux_id,
                                                              &error),
                        true);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ok &= CheckInt("tmux.debounce.yield_cd",
                       debounce_state->TmuxExecCalls(), 0);
        debounce_hooks.cd_prediction_clock_offset_ms.store(10000);
        result = WaitForTmuxStateResult(*debounce_worker, tmux_id);
        ok &= CheckBool("tmux.debounce.probe.ok", result.ok, true);
        ok &= CheckBool("tmux.debounce.cd.ok",
                        WaitForCdDirectoryResult(*debounce_worker, cd_id).ok,
                        true);
        debounce_worker->RequestStop();
        (void)debounce_worker->WaitForStopped(kWaitMs);
    } else {
        ok &= CheckBool("tmux.debounce.start", false, true);
    }

    // Reconnect clears pending/result probe state; a fresh probe is required
    // after reconnecting and disconnected state rejects new requests.
    auto reconnect_state = std::make_shared<FakeState>();
    RecordingObserver reconnect_observer;
    SessionWorkerTestHooks reconnect_hooks;
    reconnect_hooks.reconnect_delay_scale.store(0);
    std::atomic<int> factory_calls{0};
    auto reconnect_worker = MakeFactoryWorker(
        reconnect_state, &reconnect_observer, &reconnect_hooks,
        &factory_calls);
    ok &= CheckBool("tmux.reconnect.create", reconnect_worker != nullptr,
                    true);
    if (reconnect_worker && reconnect_worker->Start(nullptr) &&
        WaitForState(*reconnect_worker, SessionState::kRunning)) {
        reconnect_state->SetTmuxExecResponse("%5\tbash\t/srv\t0\t0\n");
        std::uint64_t reconnect_id = 0;
        ok &= CheckBool("tmux.reconnect.first.post",
                        reconnect_worker->PostTmuxStateRequest(
                            &reconnect_id, &error),
                        true);
        ok &= CheckBool("tmux.reconnect.first.notify",
                        WaitUntil([&reconnect_observer]() {
                            return reconnect_observer.tmux_count() > 0;
                        }),
                        true);
        reconnect_state->connect_ok.store(false);
        reconnect_hooks.reconnect_requested.store(true);
        ok &= CheckBool("tmux.reconnect.disconnected",
                        WaitForState(*reconnect_worker,
                                     SessionState::kDisconnected, 5000),
                        true);
        TmuxStateResult stale;
        ok &= CheckBool("tmux.reconnect.result_cleared",
                        reconnect_worker->TakeTmuxStateResult(&stale), false);
        request_id = 99;
        ok &= CheckBool("tmux.reconnect.disconnected.post",
                        reconnect_worker->PostTmuxStateRequest(
                            &request_id, &error),
                        false);
        ok &= CheckCode("tmux.reconnect.disconnected.code", error.code,
                        SessionErrorCode::kBusy);
        ok &= CheckBool("tmux.reconnect.disconnected.id",
                        request_id == 0, true);

        reconnect_state->connect_ok.store(true);
        ok &= CheckBool("tmux.reconnect.manual",
                        reconnect_worker->RequestReconnect(&error), true);
        ok &= CheckBool("tmux.reconnect.running",
                        WaitForState(*reconnect_worker,
                                     SessionState::kRunning, 5000),
                        true);
        ok &= CheckBool("tmux.reconnect.no_old_result",
                        reconnect_worker->TakeTmuxStateResult(&stale), false);
        reconnect_state->SetTmuxExecResponse("%6\tbash\t/new\t0\t0\n");
        request_id = 0;
        ok &= CheckBool("tmux.reconnect.after.post",
                        reconnect_worker->PostTmuxStateRequest(&request_id,
                                                               &error),
                        true);
        result = WaitForTmuxStateResult(*reconnect_worker, request_id);
        ok &= CheckBool("tmux.reconnect.after.ok", result.ok, true);
        ok &= CheckString("tmux.reconnect.after.pane", result.pane_id, "%6");
        ok &= CheckInt("tmux.reconnect.exec_calls",
                       reconnect_state->TmuxExecCalls(), 2);
        reconnect_worker->RequestStop();
        (void)reconnect_worker->WaitForStopped(kWaitMs);
    } else {
        ok &= CheckBool("tmux.reconnect.start", false, true);
    }
    return ok;
}

bool TestCdDirectoryPrediction()
{
    bool ok = true;
    using namespace sutty::session;
    ok &= CheckInt("cd.const.debounce", static_cast<int>(kCdPredictionDebounceMs),
                   250);
    ok &= CheckInt("cd.const.timeout", static_cast<int>(kCdPredictionTimeoutMs),
                   500);
    ok &= CheckInt("cd.const.ttl", static_cast<int>(kCdPredictionCacheTtlMs),
                   3000);
    ok &= CheckBool("cd.const.output_bytes",
                    kCdPredictionMaxOutputBytes == 64u * 1024u, true);
    ok &= CheckInt("cd.const.entries", static_cast<int>(kCdPredictionMaxEntries),
                   200);
    ok &= CheckInt("cd.const.cache_entries",
                   static_cast<int>(kCdPredictionMaxCacheEntries), 16);

    auto state = std::make_shared<FakeState>();
    state->block_connect = true;
    RecordingObserver observer;
    SessionWorkerTestHooks hooks;
    hooks.cd_prediction_debounce_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("cd.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    SessionError error;
    std::uint64_t request_id = 0;
    CdDirectoryQuery query;
    query.root = CdDirectoryQueryRoot::kAbsolute;
    query.directory = "/srv/app";
    ok &= CheckBool("cd.idle.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    false);
    ok &= CheckCode("cd.idle.code", error.code,
                    SessionErrorCode::kNotInitialized);
    ok &= CheckBool("cd.idle.id", request_id == 0, true);
    ok &= CheckBool("cd.null.post",
                    worker->PostCdDirectoryRequest(query, nullptr, &error),
                    false);
    ok &= CheckCode("cd.null.code", error.code,
                    SessionErrorCode::kInvalidArgument);

    CdDirectoryQuery invalid = query;
    invalid.directory = "relative";
    ok &= CheckBool("cd.invalid.cwd",
                    worker->PostCdDirectoryRequest(invalid, &request_id,
                                                   &error),
                    false);
    ok &= CheckCode("cd.invalid.cwd.code", error.code,
                    SessionErrorCode::kInvalidArgument);
    invalid.root = CdDirectoryQueryRoot::kHome;
    invalid.directory = "/absolute";
    ok &= CheckBool("cd.invalid.home",
                    worker->PostCdDirectoryRequest(invalid, &request_id,
                                                   &error),
                    false);
    invalid.directory = "bad\npath";
    ok &= CheckBool("cd.invalid.control",
                    worker->PostCdDirectoryRequest(invalid, &request_id,
                                                   &error),
                    false);
    invalid.directory.clear();
    invalid.directory.push_back('/');
    invalid.directory.append(4097u, 'a');
    ok &= CheckBool("cd.invalid.length",
                    worker->PostCdDirectoryRequest(invalid, &request_id,
                                                   &error),
                    false);
    ok &= CheckCode("cd.invalid.length.code", error.code,
                    SessionErrorCode::kInvalidArgument);

    ok &= CheckBool("cd.start", worker->Start(&error), true);
    ok &= CheckBool("cd.connect.blocked",
                    WaitUntil([&state]() { return state->Contains("connect"); }),
                    true);
    request_id = 0;
    ok &= CheckBool("cd.starting.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    false);
    ok &= CheckCode("cd.starting.code", error.code, SessionErrorCode::kBusy);
    ok &= CheckBool("cd.starting.id", request_id == 0, true);

    state->ReleaseConnect();
    ok &= CheckBool("cd.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    if (!ok) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }

    // Absolute path with shell metacharacters is single-quote escaped and
    // executed through the fixed /bin/sh wrapper with timeout 500 ms.
    state->SetCdExecResponse("docs/\nnotes/\n");
    query.root = CdDirectoryQueryRoot::kAbsolute;
    query.directory = "/srv/a b'c;$HOME";
    request_id = 0;
    ok &= CheckBool("cd.abs.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    CdDirectoryResult result =
        WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.abs.ok", result.ok, true);
    ok &= CheckBool("cd.abs.request", result.request_id == request_id, true);
    ok &= CheckString("cd.abs.raw", result.raw, "docs/\nnotes/\n");
    ok &= CheckBool("cd.abs.truncated", result.truncated, false);
    ok &= CheckInt("cd.abs.notify", observer.cd_count() > 0 ? 1 : 0, 1);
    ok &= CheckInt("cd.abs.timeout_ms",
                   static_cast<int>(state->CdExecLastTimeoutMs()),
                   static_cast<int>(kCdPredictionTimeoutMs));
    const std::string abs_command = state->CdExecLastCommand();
    ok &= CheckBool("cd.abs.command_sh",
                    abs_command.rfind("/bin/sh -c '", 0) == 0, true);
    ok &= CheckBool("cd.abs.command_ls",
                    abs_command.find("ls -1pA \"$d\"") != std::string::npos,
                    true);
    ok &= CheckBool("cd.abs.command_quoted",
                    abs_command.find("'/srv/a b'\\''c;$HOME'") !=
                        std::string::npos,
                    true);
    ok &= CheckBool("cd.abs.command_abs_arg",
                    abs_command.size() >= 2 &&
                        abs_command.substr(abs_command.size() - 2) == " 0",
                    true);

    // Home-relative query expands only on the remote side through $HOME.
    state->SetCdExecResponse("projects/\n");
    query.root = CdDirectoryQueryRoot::kHome;
    query.directory = "work/it's";
    request_id = 0;
    ok &= CheckBool("cd.home.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.home.ok", result.ok, true);
    ok &= CheckString("cd.home.raw", result.raw, "projects/\n");
    const std::string home_command = state->CdExecLastCommand();
    ok &= CheckBool("cd.home.command",
                    home_command.find("$HOME/$1") != std::string::npos &&
                        home_command.find("'work/it'\\''s' 1") !=
                            std::string::npos,
                    true);
    ok &= CheckBool("cd.home.no_local_expand",
                    home_command.find("/home/") == std::string::npos, true);

    query.directory.clear();
    request_id = 0;
    ok &= CheckBool("cd.home_root.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.home_root.ok", result.ok, true);
    ok &= CheckBool("cd.home_root.command",
                    state->CdExecLastCommand().find("'' 1") !=
                        std::string::npos,
                    true);

    // Non-zero exit status, timeout and channel failure all fail closed with
    // empty raw output while the interactive session stays running.
    state->SetCdExecResponse("partial/\n", true, false, false, 2);
    query.root = CdDirectoryQueryRoot::kAbsolute;
    query.directory = "/srv/exit";
    request_id = 0;
    ok &= CheckBool("cd.exit.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.exit.ok", result.ok, false);
    ok &= CheckString("cd.exit.raw", result.raw, "");
    ok &= CheckBool("cd.exit.truncated", result.truncated, false);
    ok &= CheckCode("cd.exit.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckBool("cd.exit.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    state->SetCdExecResponse("", false, false, true);
    query.directory = "/srv/timeout";
    request_id = 0;
    ok &= CheckBool("cd.timeout.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.timeout.ok", result.ok, false);
    ok &= CheckString("cd.timeout.raw", result.raw, "");
    ok &= CheckCode("cd.timeout.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckBool("cd.timeout.ssh_code", result.error.ssh_code == 1460, true);
    ok &= CheckBool("cd.timeout.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    state->SetCdExecResponse("", false, false, false);
    query.directory = "/srv/fail";
    request_id = 0;
    ok &= CheckBool("cd.exec_fail.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.exec_fail.ok", result.ok, false);
    ok &= CheckCode("cd.exec_fail.code", result.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckBool("cd.exec_fail.session_alive",
                    worker->status().state == SessionState::kRunning, true);

    std::string oversized(70000u, 'x');
    oversized.push_back('\n');
    state->SetCdExecResponse(oversized);
    query.root = CdDirectoryQueryRoot::kCwd;
    query.directory = "/home/jm";
    request_id = 0;
    ok &= CheckBool("cd.cap.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.cap.ok", result.ok, true);
    ok &= CheckBool("cd.cap.truncated", result.truncated, true);
    ok &= CheckBool("cd.cap.size",
                    result.raw.size() == kCdPredictionMaxOutputBytes, true);

    // Latest-wins while an exec is blocked: the stale first result is dropped
    // and only the second request is delivered.
    state->SetBlockCdExec(true);
    state->SetCdExecResponse("first/\n");
    query.root = CdDirectoryQueryRoot::kAbsolute;
    query.directory = "/tmp/first";
    std::uint64_t first_id = 0;
    std::uint64_t second_id = 0;
    ok &= CheckBool("cd.latest.first.post",
                    worker->PostCdDirectoryRequest(query, &first_id, &error),
                    true);
    ok &= CheckBool("cd.latest.first.started",
                    WaitUntil([&state]() { return state->CdExecStarted(); }),
                    true);
    state->SetCdExecResponse("second/\n");
    query.directory = "/tmp/second";
    ok &= CheckBool("cd.latest.second.post",
                    worker->PostCdDirectoryRequest(query, &second_id, &error),
                    true);
    ok &= CheckBool("cd.latest.order", second_id > first_id, true);
    state->ReleaseCdExec();
    result = WaitForCdDirectoryResult(*worker, second_id);
    ok &= CheckBool("cd.latest.ok", result.ok, true);
    ok &= CheckBool("cd.latest.request", result.request_id == second_id, true);
    ok &= CheckString("cd.latest.raw", result.raw, "second/\n");
    ok &= CheckInt("cd.latest.exec_calls",
                   state->CdExecCalls() >= 2 ? 2 : 1, 2);
    ok &= CheckBool("cd.latest.last_command",
                    state->CdExecLastCommand().find("/tmp/second") !=
                        std::string::npos,
                    true);
    CdDirectoryResult extra;
    ok &= CheckBool("cd.latest.no_stale",
                    worker->TakeCdDirectoryResult(&extra), false);
    state->SetBlockCdExec(false);

    // Directory requests use a separate slot from remote history: posting a
    // cd query must not cancel or overwrite an in-flight/finished history query.
    state->SetCdExecResponse("dirA/\n");
    state->SetHistoryExecResponse("sutty-history-v1:bash\nhistory-line\n");
    state->SetBlockHistoryExec(true);
    std::uint64_t history_id = 0;
    ok &= CheckBool("cd.slot.history.post",
                    worker->PostRemoteHistoryRequest(&history_id, &error),
                    true);
    ok &= CheckBool("cd.slot.history.started",
                    WaitUntil([&state]() {
                        return state->HistoryExecStarted();
                    }),
                    true);
    query.directory = "/tmp/dirA";
    std::uint64_t cd_id = 0;
    ok &= CheckBool("cd.slot.cd.post",
                    worker->PostCdDirectoryRequest(query, &cd_id, &error),
                    true);
    ok &= CheckBool("cd.slot.history.pending",
                    worker->status().state == SessionState::kRunning, true);
    state->ReleaseHistoryExec();
    result = WaitForCdDirectoryResult(*worker, cd_id);
    ok &= CheckString("cd.slot.cd.raw", result.raw, "dirA/\n");
    RemoteHistoryResult history_result;
    ok &= CheckBool("cd.slot.history.result",
                    worker->TakeRemoteHistoryResult(&history_result), true);
    ok &= CheckBool("cd.slot.history.id",
                    history_result.request_id == history_id, true);
    ok &= CheckBool("cd.slot.history.ok", history_result.ok, true);
    ok &= CheckString("cd.slot.history.raw", history_result.raw,
                      "history-line\n");
    state->SetBlockHistoryExec(false);

    worker->RequestStop();
    ok &= CheckBool("cd.stop.wait", worker->WaitForStopped(kWaitMs), true);
    request_id = 0;
    ok &= CheckBool("cd.stop.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    false);
    ok &= CheckCode("cd.stop.code", error.code, SessionErrorCode::kStopped);
    ok &= CheckBool("cd.stop.id", request_id == 0, true);

    // Default 250 ms debounce coalesces rapid posts; the clock test hook
    // advances the deadline without a wall-clock sleep dependency.
    auto debounce_state = std::make_shared<FakeState>();
    RecordingObserver debounce_observer;
    SessionWorkerTestHooks debounce_hooks;
    auto debounce_worker =
        MakeWorker(debounce_state, &debounce_observer, &debounce_hooks);
    ok &= CheckBool("cd.debounce.create", debounce_worker != nullptr, true);
    if (debounce_worker &&
        debounce_worker->Start(nullptr) &&
        WaitForState(*debounce_worker, SessionState::kRunning)) {
        debounce_state->SetCdExecResponse("one/\n");
        query.root = CdDirectoryQueryRoot::kAbsolute;
        query.directory = "/tmp/one";
        std::uint64_t debounce_first = 0;
        ok &= CheckBool("cd.debounce.first.post",
                        debounce_worker->PostCdDirectoryRequest(
                            query, &debounce_first, &error),
                        true);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        ok &= CheckInt("cd.debounce.before_due",
                       debounce_state->CdExecCalls(), 0);
        debounce_state->SetCdExecResponse("two/\n");
        query.directory = "/tmp/two";
        std::uint64_t debounce_second = 0;
        ok &= CheckBool("cd.debounce.second.post",
                        debounce_worker->PostCdDirectoryRequest(
                            query, &debounce_second, &error),
                        true);
        debounce_hooks.cd_prediction_clock_offset_ms.store(
            static_cast<long long>(kCdPredictionDebounceMs));
        result = WaitForCdDirectoryResult(*debounce_worker, debounce_second);
        ok &= CheckBool("cd.debounce.result", result.ok, true);
        ok &= CheckString("cd.debounce.raw", result.raw, "two/\n");
        ok &= CheckInt("cd.debounce.exec_calls",
                       debounce_state->CdExecCalls(), 1);
        ok &= CheckBool("cd.debounce.last_command",
                        debounce_state->CdExecLastCommand().find("/tmp/two") !=
                            std::string::npos,
                        true);
        debounce_worker->RequestStop();
        (void)debounce_worker->WaitForStopped(kWaitMs);
    } else {
        ok &= CheckBool("cd.debounce.start", false, true);
    }
    return ok;
}

bool TestCdDirectoryCacheAndCleanup()
{
    bool ok = true;
    using namespace sutty::session;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    SessionWorkerTestHooks hooks;
    hooks.cd_prediction_debounce_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("cd.cache.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    SessionError error;
    CdDirectoryQuery query;
    query.root = CdDirectoryQueryRoot::kAbsolute;
    query.directory = "/srv/cache";
    state->SetCdExecResponse("a/\nb/\n");
    std::uint64_t request_id = 0;
    ok &= CheckBool("cd.cache.first.post",
                    worker->PostCdDirectoryRequest(query, &request_id, &error),
                    true);
    CdDirectoryResult result =
        WaitForCdDirectoryResult(*worker, request_id);
    ok &= CheckBool("cd.cache.first.ok", result.ok, true);
    ok &= CheckString("cd.cache.first.raw", result.raw, "a/\nb/\n");
    ok &= CheckInt("cd.cache.first.calls", state->CdExecCalls(), 1);

    std::uint64_t hit_id = 0;
    ok &= CheckBool("cd.cache.hit.post",
                    worker->PostCdDirectoryRequest(query, &hit_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, hit_id);
    ok &= CheckBool("cd.cache.hit.ok", result.ok, true);
    ok &= CheckString("cd.cache.hit.raw", result.raw, "a/\nb/\n");
    ok &= CheckBool("cd.cache.hit.id", hit_id > request_id, true);
    ok &= CheckInt("cd.cache.hit.no_exec", state->CdExecCalls(), 1);

    // TTL expiry is deterministic through the clock offset hook.
    hooks.cd_prediction_clock_offset_ms.store(
        static_cast<long long>(kCdPredictionCacheTtlMs));
    std::uint64_t expired_id = 0;
    ok &= CheckBool("cd.cache.expire.post",
                    worker->PostCdDirectoryRequest(query, &expired_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, expired_id);
    ok &= CheckBool("cd.cache.expire.ok", result.ok, true);
    ok &= CheckInt("cd.cache.expire.calls", state->CdExecCalls(), 2);
    std::uint64_t refreshed_id = 0;
    ok &= CheckBool("cd.cache.refreshed.post",
                    worker->PostCdDirectoryRequest(query, &refreshed_id,
                                                   &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, refreshed_id);
    ok &= CheckBool("cd.cache.refreshed.ok", result.ok, true);
    ok &= CheckInt("cd.cache.refreshed.hit", state->CdExecCalls(), 2);

    // OSC 7 cwd change clears cached directory keys and pending state.
    state->PushStdout("\x1b]7;file://host/srv/other\x07");
    ok &= CheckBool("cd.cache.cwd_wait",
                    WaitUntil([&worker]() {
                        return worker->status().current_directory ==
                               "/srv/other";
                    }),
                    true);
    std::uint64_t after_cwd_id = 0;
    ok &= CheckBool("cd.cache.cwd.post",
                    worker->PostCdDirectoryRequest(query, &after_cwd_id,
                                                   &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, after_cwd_id);
    ok &= CheckBool("cd.cache.cwd.ok", result.ok, true);
    ok &= CheckInt("cd.cache.cwd.miss", state->CdExecCalls(), 3);

    // LRU capacity: the earlier /srv/cache entry is pushed out while filling
    // 16 fresh keys; touching dir_0 protects it while dir_1 becomes the victim.
    state->SetCdExecResponse("entry/\n");
    const int lru_baseline = state->CdExecCalls();
    for (int i = 0; i < static_cast<int>(kCdPredictionMaxCacheEntries); ++i) {
        query.directory = "/srv/dir_" + std::to_string(i);
        std::uint64_t id = 0;
        ok &= CheckBool("cd.cache.lru.fill.post",
                        worker->PostCdDirectoryRequest(query, &id, &error),
                        true);
        result = WaitForCdDirectoryResult(*worker, id);
        ok &= CheckBool("cd.cache.lru.fill.ok", result.ok, true);
        ok &= CheckInt("cd.cache.lru.fill.calls", state->CdExecCalls(),
                       lru_baseline + i + 1);
    }
    query.directory = "/srv/dir_0";
    std::uint64_t touch_id = 0;
    ok &= CheckBool("cd.cache.lru.touch.post",
                    worker->PostCdDirectoryRequest(query, &touch_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, touch_id);
    ok &= CheckBool("cd.cache.lru.touch.ok", result.ok, true);
    ok &= CheckInt("cd.cache.lru.touch.hit", state->CdExecCalls(),
                   lru_baseline + 16);
    query.directory = "/srv/dir_16";
    std::uint64_t evict_id = 0;
    ok &= CheckBool("cd.cache.lru.evict.post",
                    worker->PostCdDirectoryRequest(query, &evict_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, evict_id);
    ok &= CheckBool("cd.cache.lru.evict.ok", result.ok, true);
    ok &= CheckInt("cd.cache.lru.evict.calls", state->CdExecCalls(),
                   lru_baseline + 17);
    query.directory = "/srv/dir_0";
    std::uint64_t keep_id = 0;
    ok &= CheckBool("cd.cache.lru.keep.post",
                    worker->PostCdDirectoryRequest(query, &keep_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, keep_id);
    ok &= CheckInt("cd.cache.lru.keep.hit", state->CdExecCalls(),
                   lru_baseline + 17);
    query.directory = "/srv/dir_1";
    std::uint64_t evicted_id = 0;
    ok &= CheckBool("cd.cache.lru.evicted.post",
                    worker->PostCdDirectoryRequest(query, &evicted_id, &error),
                    true);
    result = WaitForCdDirectoryResult(*worker, evicted_id);
    ok &= CheckInt("cd.cache.lru.evicted.miss", state->CdExecCalls(),
                   lru_baseline + 18);

    worker->RequestStop();
    ok &= CheckBool("cd.cache.stop", worker->WaitForStopped(kWaitMs), true);

    // Reconnect cleanup and non-running state rejection on a factory worker.
    auto reconnect_state = std::make_shared<FakeState>();
    RecordingObserver reconnect_observer;
    SessionWorkerTestHooks reconnect_hooks;
    reconnect_hooks.cd_prediction_debounce_ms.store(0);
    reconnect_hooks.reconnect_delay_scale.store(0);
    std::atomic<int> factory_calls{0};
    auto reconnect_worker = MakeFactoryWorker(
        reconnect_state, &reconnect_observer, &reconnect_hooks, &factory_calls);
    ok &= CheckBool("cd.reconnect.create", reconnect_worker != nullptr, true);
    if (reconnect_worker &&
        reconnect_worker->Start(nullptr) &&
        WaitForState(*reconnect_worker, SessionState::kRunning)) {
        reconnect_state->SetCdExecResponse("one/\n");
        query.root = CdDirectoryQueryRoot::kAbsolute;
        query.directory = "/srv/reconnect";
        std::uint64_t first = 0;
        ok &= CheckBool("cd.reconnect.first.post",
                        reconnect_worker->PostCdDirectoryRequest(
                            query, &first, &error),
                        true);
        result = WaitForCdDirectoryResult(*reconnect_worker, first);
        ok &= CheckBool("cd.reconnect.first.ok", result.ok, true);
        ok &= CheckInt("cd.reconnect.first.calls",
                       reconnect_state->CdExecCalls(), 1);
        std::uint64_t cached = 0;
        ok &= CheckBool("cd.reconnect.cached.post",
                        reconnect_worker->PostCdDirectoryRequest(
                            query, &cached, &error),
                        true);
        result = WaitForCdDirectoryResult(*reconnect_worker, cached);
        ok &= CheckInt("cd.reconnect.cached.hit",
                       reconnect_state->CdExecCalls(), 1);

        reconnect_state->connect_ok.store(false);
        reconnect_hooks.reconnect_requested.store(true);
        ok &= CheckBool("cd.reconnect.disconnected",
                        WaitForState(*reconnect_worker,
                                     SessionState::kDisconnected, 5000),
                        true);
        request_id = 0;
        ok &= CheckBool("cd.reconnect.disconnected.post",
                        reconnect_worker->PostCdDirectoryRequest(
                            query, &request_id, &error),
                        false);
        ok &= CheckCode("cd.reconnect.disconnected.code", error.code,
                        SessionErrorCode::kBusy);
        reconnect_state->connect_ok.store(true);
        ok &= CheckBool("cd.reconnect.manual",
                        reconnect_worker->RequestReconnect(&error), true);
        ok &= CheckBool("cd.reconnect.running",
                        WaitForState(*reconnect_worker, SessionState::kRunning,
                                     5000),
                        true);
        std::uint64_t after_reconnect = 0;
        ok &= CheckBool("cd.reconnect.after.post",
                        reconnect_worker->PostCdDirectoryRequest(
                            query, &after_reconnect, &error),
                        true);
        result = WaitForCdDirectoryResult(*reconnect_worker, after_reconnect);
        ok &= CheckBool("cd.reconnect.after.ok", result.ok, true);
        ok &= CheckInt("cd.reconnect.cache_cleared",
                       reconnect_state->CdExecCalls(), 2);
        reconnect_worker->RequestStop();
        (void)reconnect_worker->WaitForStopped(kWaitMs);
    } else {
        ok &= CheckBool("cd.reconnect.start", false, true);
    }
    return ok;
}

bool TestScrollAltScreen()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("scroll_alt.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    PushNumberedLines(*state, 0, 32);
    ok &= CheckBool("scroll_alt.primary_history",
                    WaitForFrameText(*worker, L"line31") != nullptr, true);

    state->PushStdout("\x1b[?1049h");
    FrameSnapshotPtr alt = WaitForFrameIf(
        *worker, [](const FrameSnapshot& frame) {
            return frame.screen.alt_screen;
        });
    ok &= CheckBool("scroll_alt.enter", alt != nullptr, true);
    if (alt) {
        ok &= CheckInt("scroll_alt.max", alt->scroll_max_offset, 0);
        ok &= CheckInt("scroll_alt.offset", alt->screen.scroll_offset, 0);
    }

    SessionError error;
    ok &= CheckBool("scroll_alt.post", worker->PostScroll(5, &error), true);
    FrameSnapshotPtr alt_scroll = WaitForFrameIf(
        *worker, [](const FrameSnapshot& frame) {
            return frame.screen.alt_screen;
        });
    ok &= CheckBool("scroll_alt.frame", alt_scroll != nullptr, true);
    if (alt_scroll) {
        ok &= CheckInt("scroll_alt.post_max", alt_scroll->scroll_max_offset, 0);
        ok &= CheckInt("scroll_alt.post_offset",
                       alt_scroll->screen.scroll_offset, 0);
    }

    state->PushStdout("\x1b[?1049l");
    FrameSnapshotPtr primary = WaitForFrameIf(
        *worker, [](const FrameSnapshot& frame) {
            return !frame.screen.alt_screen;
        });
    ok &= CheckBool("scroll_alt.exit", primary != nullptr, true);
    if (primary) {
        ok &= CheckInt("scroll_alt.exit_offset",
                       primary->screen.scroll_offset, 0);
        ok &= CheckBool("scroll_alt.exit_max",
                        primary->scroll_max_offset > 0, true);
    }

    worker->RequestStop();
    ok &= CheckBool("scroll_alt.stopped", worker->WaitForStopped(kWaitMs),
                    true);
    return ok;
}

bool TestStopPriority()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    state->block_write = true;
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("stop.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    ok &= CheckBool("stop.post_a", worker->PostInput("a", nullptr), true);
    ok &= CheckBool("stop.write_a_seen",
                    WaitUntil([state]() {
                        return state->Contains("write:a");
                    }),
                    true);
    ok &= CheckBool("stop.post_b", worker->PostInput("b", nullptr), true);
    worker->RequestStop();
    state->ReleaseWrite();
    ok &= CheckBool("stop.closed", worker->WaitForStopped(kWaitMs), true);
    ok &= CheckBool("stop.write_b_absent", state->Contains("write:b"), false);
    return ok;
}

bool TestDestructorStops()
{
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    {
        auto worker = MakeWorker(state, &observer, nullptr);
        if (!worker || !worker->Start(nullptr) ||
            !WaitForState(*worker, SessionState::kRunning)) {
            return false;
        }
        (void)worker->TakeLatestFrame();
    }
    return CheckInt("destructor.close_count", state->close_count.load(), 1);
}

bool TestUnstartedDestructorClearsSecrets()
{
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    {
        auto worker = MakeWorker(state, &observer, &hooks);
        if (!worker) {
            return false;
        }
        // F-13: Start() was never called, so only the destructor can clear the
        // password/passphrase copied into the worker at construction.
    }
    return CheckBool("destructor.unstarted_secret_cleared",
                     hooks.auth_secrets_cleared.load(), true);
}

bool TestPublishThrottle()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(500);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("publish.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial;
    const bool initial_seen = WaitUntil([&worker, &initial]() {
        initial = worker->TakeLatestFrame();
        return initial != nullptr;
    });
    ok &= CheckBool("publish.initial", initial_seen, true);
    if (!initial) {
        return false;
    }
    const std::uint64_t initial_generation = initial->generation;
    ok &= CheckBool("publish.initial_frames_seen",
                    WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 1;
                    }),
                    true);
    ok &= CheckInt("publish.initial_frames",
                   static_cast<int>(hooks.published_frames.load()), 1);

    state->PushStdout("t");
    ok &= CheckBool("publish.processed",
                    WaitUntil([state]() {
                        return state->stdout_reads.load() > 0;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("publish.throttled_frames",
                   static_cast<int>(hooks.published_frames.load()), 1);
    ok &= CheckInt("publish.throttled_generation",
                   static_cast<int>(worker->status().generation),
                   static_cast<int>(initial_generation));

    hooks.publish_interval_ms.store(0);
    ok &= CheckBool("publish.deferred",
                    WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 2;
                    }),
                    true);
    FrameSnapshotPtr delayed = worker->TakeLatestFrame();
    ok &= CheckBool("publish.deferred_frame", delayed != nullptr, true);
    if (delayed) {
        ok &= CheckBool("publish.deferred_text",
                        SnapshotContains(delayed->screen, L"t"), true);
        ok &= CheckBool("publish.deferred_generation",
                        delayed->generation > initial_generation, true);
    }

    hooks.publish_interval_ms.store(500);
    SessionError error;
    ok &= CheckBool("publish.resize_post", worker->PostResize(100, 40, &error),
                    true);
    FrameSnapshotPtr resized = WaitForFrameSize(*worker, 40, 100, 1000);
    ok &= CheckBool("publish.resize_forced", resized != nullptr, true);

    worker->RequestStop();
    ok &= CheckBool("publish.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestFinalFrameForced()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(5000);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("final.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    state->PushStdout("z");
    ok &= CheckBool("final.processed",
                    WaitUntil([state]() {
                        return state->stdout_reads.load() > 0;
                    }),
                    true);
    state->SetRemoteClosed();
    FrameSnapshotPtr final_frame = WaitForFrameText(*worker, L"z", 1000);
    ok &= CheckBool("final.frame", final_frame != nullptr, true);
    ok &= CheckBool("final.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    ok &= CheckBool("final.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestFinalFrameWithFullMailbox()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("final_full.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial;
    const bool initial_seen = WaitUntil([&worker, &initial]() {
        initial = worker->TakeLatestFrame();
        return initial != nullptr;
    });
    ok &= CheckBool("final_full.initial", initial_seen, true);
    if (!initial) {
        return false;
    }

    state->PushStdout("A");
    ok &= CheckBool("final_full.a", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 2;
                    }),
                    true);
    state->PushStdout("B");
    ok &= CheckBool("final_full.b", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 3;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const int reads_before_full = state->stdout_reads.load();
    state->PushStdout("C");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ok &= CheckInt("final_full.pause_read", state->stdout_reads.load(),
                   reads_before_full);

    // The mailbox holds A and AB. Remote close must not discard C just
    // because the UI has not consumed the two pending frames yet.
    state->SetRemoteClosed();
    FrameSnapshotPtr pending = worker->TakeLatestFrame();
    ok &= CheckBool("final_full.pending", pending != nullptr, true);
    if (pending) {
        ok &= CheckBool("final_full.pending_text",
                        SnapshotContains(pending->screen, L"AB"), true);
    }

    FrameSnapshotPtr final_frame = WaitForFrameText(*worker, L"ABC", 1000);
    ok &= CheckBool("final_full.frame", final_frame != nullptr, true);
    ok &= CheckBool("final_full.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    ok &= CheckBool("final_full.stopped", worker->WaitForStopped(kWaitMs), true);
    const SessionStatus final_status = worker->status();
    ok &= CheckReason("final_full.reason", final_status.end_reason,
                      SessionEndReason::kRemoteClosed);
    return ok;
}

bool TestMailboxBackpressure()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("mailbox.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial;
    const bool initial_seen = WaitUntil([&worker, &initial]() {
        initial = worker->TakeLatestFrame();
        return initial != nullptr;
    });
    ok &= CheckBool("mailbox.initial", initial_seen, true);
    if (!initial) {
        return false;
    }

    state->PushStdout("A");
    ok &= CheckBool("mailbox.a", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 2;
                    }),
                    true);
    state->PushStdout("B");
    ok &= CheckBool("mailbox.b", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 3;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("mailbox.notify_coalesced", observer.frame_count(), 2);

    const std::uint64_t published_before_pause = hooks.published_frames.load();
    const int reads_before_pause = state->stdout_reads.load();
    state->PushStdout("C");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ok &= CheckInt("mailbox.pause_publish",
                   static_cast<int>(hooks.published_frames.load()),
                   static_cast<int>(published_before_pause));
    ok &= CheckInt("mailbox.pause_read", state->stdout_reads.load(),
                   reads_before_pause);

    FrameSnapshotPtr latest = worker->TakeLatestFrame();
    ok &= CheckBool("mailbox.latest", latest != nullptr, true);
    if (latest) {
        ok &= CheckInt("mailbox.latest_generation",
                       static_cast<int>(latest->generation), 3);
        ok &= CheckBool("mailbox.latest_text",
                        SnapshotContains(latest->screen, L"AB"), true);
    }

    ok &= CheckBool("mailbox.release", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 4;
                    }),
                    true);
    FrameSnapshotPtr resumed = worker->TakeLatestFrame();
    ok &= CheckBool("mailbox.resumed_frame", resumed != nullptr, true);
    if (resumed) {
        ok &= CheckInt("mailbox.resumed_generation",
                       static_cast<int>(resumed->generation), 4);
        ok &= CheckBool("mailbox.resumed_text",
                        SnapshotContains(resumed->screen, L"ABC"), true);
    }
    ok &= CheckBool("mailbox.notify_resumed",
                    WaitUntil([&observer]() {
                        return observer.frame_count() >= 3;
                    }),
                    true);
    ok &= CheckInt("mailbox.notify_count", observer.frame_count(), 3);

    worker->RequestStop();
    ok &= CheckBool("mailbox.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestPresentationInactive()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("presentation.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    worker->SetPresentationActive(false);
    if (!worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Inactive from before Start: the initial full frame is deferred, and
    // nothing reaches the mailbox or observer.
    FrameSnapshotPtr initial = worker->TakeLatestFrame();
    ok &= CheckBool("presentation.inactive_initial", initial == nullptr, true);
    ok &= CheckInt("presentation.inactive_published",
                   static_cast<int>(hooks.published_frames.load()), 0);
    ok &= CheckInt("presentation.inactive_notify", observer.frame_count(), 0);
    ok &= CheckInt("presentation.inactive_generation",
                   static_cast<int>(worker->status().generation), 0);

    const int reads_before = state->stdout_reads.load();
    state->PushStdout("A");
    ok &= CheckBool("presentation.inactive_read",
                    WaitUntil([state, reads_before]() {
                        return state->stdout_reads.load() > reads_before;
                    }),
                    true);

    SessionError input_error;
    ok &= CheckBool("presentation.inactive_input",
                    worker->PostInput("x", &input_error), true);
    ok &= CheckBool("presentation.inactive_write",
                    WaitUntil([state]() {
                        return state->Contains("write:x");
                    }),
                    true);

    SessionError resize_error;
    ok &= CheckBool("presentation.inactive_resize",
                    worker->PostResize(100, 40, &resize_error), true);
    ok &= CheckBool("presentation.inactive_resize_seen",
                    WaitUntil([state]() {
                        return state->Contains("resize:100x40");
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ok &= CheckInt("presentation.inactive_published_after",
                   static_cast<int>(hooks.published_frames.load()), 0);
    ok &= CheckInt("presentation.inactive_generation_after",
                   static_cast<int>(worker->status().generation), 0);
    ok &= CheckInt("presentation.inactive_notify_after",
                   observer.frame_count(), 0);

    worker->SetPresentationActive(true);
    FrameSnapshotPtr activated = WaitForFrameSize(*worker, 40, 100);
    ok &= CheckBool("presentation.activation_frame", activated != nullptr,
                    true);
    if (activated) {
        ok &= CheckInt("presentation.activation_generation",
                       static_cast<int>(activated->generation), 1);
        ok &= CheckBool("presentation.activation_text",
                        SnapshotContains(activated->screen, L"A"), true);
        ok &= CheckBool("presentation.activation_full",
                        activated->full_repaint, true);
    }
    ok &= CheckInt("presentation.activation_published",
                   static_cast<int>(hooks.published_frames.load()), 1);
    ok &= CheckInt("presentation.activation_notify", observer.frame_count(), 1);

    worker->SetPresentationActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation.activation_idempotent_generation",
                   static_cast<int>(worker->status().generation), 1);
    ok &= CheckInt("presentation.activation_idempotent_published",
                   static_cast<int>(hooks.published_frames.load()), 1);
    ok &= CheckInt("presentation.activation_idempotent_notify",
                   observer.frame_count(), 1);

    worker->RequestStop();
    ok &= CheckBool("presentation.stopped", worker->WaitForStopped(kWaitMs),
                    true);
    return ok;
}

bool TestPresentationMailbox()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("presentation_mailbox.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial;
    const bool initial_seen = WaitUntil([&worker, &initial]() {
        initial = worker->TakeLatestFrame();
        return initial != nullptr;
    });
    ok &= CheckBool("presentation_mailbox.initial", initial_seen, true);
    if (!initial) {
        return false;
    }

    state->PushStdout("A");
    ok &= CheckBool("presentation_mailbox.a", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 2;
                    }),
                    true);
    state->PushStdout("B");
    ok &= CheckBool("presentation_mailbox.b", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 3;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_mailbox.notify_full", observer.frame_count(),
                   2);

    // Phase 1: the background worker must read past a full mailbox and keep
    // the pending frame intact for the UI.
    worker->SetPresentationActive(false);
    const int reads_before_c = state->stdout_reads.load();
    state->PushStdout("C");
    ok &= CheckBool("presentation_mailbox.read_past_full",
                    WaitUntil([state, reads_before_c]() {
                        return state->stdout_reads.load() > reads_before_c;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_mailbox.no_publish",
                   static_cast<int>(hooks.published_frames.load()), 3);
    ok &= CheckInt("presentation_mailbox.no_notify", observer.frame_count(), 2);
    ok &= CheckInt("presentation_mailbox.no_generation",
                   static_cast<int>(worker->status().generation), 3);

    FrameSnapshotPtr retained = worker->TakeLatestFrame();
    ok &= CheckBool("presentation_mailbox.retained", retained != nullptr, true);
    if (retained) {
        ok &= CheckInt("presentation_mailbox.retained_generation",
                       static_cast<int>(retained->generation), 3);
        ok &= CheckBool("presentation_mailbox.retained_text",
                        SnapshotContains(retained->screen, L"AB"), true);
    }

    worker->SetPresentationActive(true);
    ok &= CheckBool("presentation_mailbox.activation_published",
                    WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 4;
                    }),
                    true);
    FrameSnapshotPtr activated = worker->TakeLatestFrame();
    ok &= CheckBool("presentation_mailbox.activation_frame",
                    activated != nullptr, true);
    if (activated) {
        ok &= CheckInt("presentation_mailbox.activation_generation",
                       static_cast<int>(activated->generation), 4);
        ok &= CheckBool("presentation_mailbox.activation_text",
                        SnapshotContains(activated->screen, L"ABC"), true);
        ok &= CheckBool("presentation_mailbox.activation_full",
                        activated->full_repaint, true);
    }
    ok &= CheckInt("presentation_mailbox.activation_notify",
                   observer.frame_count(), 3);

    // Phase 2: return to active, fill the mailbox again, then switch away and
    // verify activation replaces the newest pending frame instead of failing.
    state->PushStdout("D");
    ok &= CheckBool("presentation_mailbox.d", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 5;
                    }),
                    true);
    state->PushStdout("E");
    ok &= CheckBool("presentation_mailbox.e", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 6;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_mailbox.notify_second_full",
                   observer.frame_count(), 4);

    worker->SetPresentationActive(false);
    const int reads_before_f = state->stdout_reads.load();
    state->PushStdout("F");
    ok &= CheckBool("presentation_mailbox.read_past_second_full",
                    WaitUntil([state, reads_before_f]() {
                        return state->stdout_reads.load() > reads_before_f;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_mailbox.second_no_publish",
                   static_cast<int>(hooks.published_frames.load()), 6);
    ok &= CheckInt("presentation_mailbox.second_no_notify",
                   observer.frame_count(), 4);

    worker->SetPresentationActive(true);
    ok &= CheckBool("presentation_mailbox.replaced_published",
                    WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 7;
                    }),
                    true);
    FrameSnapshotPtr replaced = worker->TakeLatestFrame();
    ok &= CheckBool("presentation_mailbox.replaced", replaced != nullptr, true);
    if (replaced) {
        ok &= CheckInt("presentation_mailbox.replaced_generation",
                       static_cast<int>(replaced->generation), 7);
        ok &= CheckBool("presentation_mailbox.replaced_text",
                        SnapshotContains(replaced->screen, L"ABCDEF"), true);
        ok &= CheckBool("presentation_mailbox.replaced_full",
                        replaced->full_repaint, true);
    }
    ok &= CheckInt("presentation_mailbox.replaced_notify",
                   observer.frame_count(), 5);

    worker->SetPresentationActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_mailbox.idempotent_generation",
                   static_cast<int>(worker->status().generation), 7);
    ok &= CheckInt("presentation_mailbox.idempotent_published",
                   static_cast<int>(hooks.published_frames.load()), 7);
    ok &= CheckInt("presentation_mailbox.idempotent_notify",
                   observer.frame_count(), 5);

    worker->RequestStop();
    ok &= CheckBool("presentation_mailbox.stopped",
                    worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestPresentationBackgroundFinal()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("presentation_final.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }

    FrameSnapshotPtr initial;
    const bool initial_seen = WaitUntil([&worker, &initial]() {
        initial = worker->TakeLatestFrame();
        return initial != nullptr;
    });
    ok &= CheckBool("presentation_final.initial", initial_seen, true);
    if (!initial) {
        return false;
    }

    state->PushStdout("A");
    ok &= CheckBool("presentation_final.a", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 2;
                    }),
                    true);
    state->PushStdout("B");
    ok &= CheckBool("presentation_final.b", WaitUntil([&hooks]() {
                        return hooks.published_frames.load() >= 3;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    worker->SetPresentationActive(false);
    const int reads_before_c = state->stdout_reads.load();
    state->PushStdout("C");
    ok &= CheckBool("presentation_final.read_past_full",
                    WaitUntil([state, reads_before_c]() {
                        return state->stdout_reads.load() > reads_before_c;
                    }),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_final.no_publish",
                   static_cast<int>(hooks.published_frames.load()), 3);

    state->SetRemoteClosed();
    ok &= CheckBool("presentation_final.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    ok &= CheckBool("presentation_final.stopped",
                    worker->WaitForStopped(kWaitMs), true);

    // The background close retains one replacement frame but must not wake the
    // UI with kFrameReady.
    const SessionStatus final_status = worker->status();
    ok &= CheckInt("presentation_final.generation",
                   static_cast<int>(final_status.generation), 4);
    ok &= CheckInt("presentation_final.published",
                   static_cast<int>(hooks.published_frames.load()), 4);
    ok &= CheckInt("presentation_final.notify_silent", observer.frame_count(),
                   2);

    // Terminal activation must keep the retained final frame as-is.
    worker->SetPresentationActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ok &= CheckInt("presentation_final.terminal_generation",
                   static_cast<int>(worker->status().generation), 4);
    ok &= CheckInt("presentation_final.terminal_notify", observer.frame_count(),
                   2);

    FrameSnapshotPtr final_frame = worker->TakeLatestFrame();
    ok &= CheckBool("presentation_final.frame", final_frame != nullptr, true);
    if (final_frame) {
        ok &= CheckInt("presentation_final.frame_generation",
                       static_cast<int>(final_frame->generation), 4);
        ok &= CheckBool("presentation_final.frame_text",
                        SnapshotContains(final_frame->screen, L"ABC"), true);
        ok &= CheckBool("presentation_final.frame_full",
                        final_frame->full_repaint, true);
    }
    ok &= CheckReason("presentation_final.reason", final_status.end_reason,
                      SessionEndReason::kRemoteClosed);
    // P2-07e-1: a remote close is terminal and never starts an automatic retry.
    ok &= CheckInt("presentation_final.reconnect_attempts",
                   hooks.reconnect_attempts.load(), 0);
    ok &= CheckInt("presentation_final.reconnect_attempt",
                   static_cast<int>(final_status.reconnect_attempt), 0);
    ok &= CheckInt("presentation_final.reconnect_max",
                   static_cast<int>(final_status.reconnect_max_attempts), 0);
    return ok;
}

bool TestCopyText()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("copy.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    std::string text = "sentinel";
    SessionError error;
    ok &= CheckBool("copy.before-start",
                    worker->CopyText(MakeRange(1, 0, 1, 1), &text, &error),
                    false);
    ok &= CheckCode("copy.before-start.code", error.code,
                    SessionErrorCode::kNotInitialized);
    ok &= CheckBool("copy.before-start.empty", text.empty(), true);

    ok &= CheckBool("copy.start", worker->Start(&error), true);
    if (!WaitForState(*worker, SessionState::kRunning)) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    (void)worker->TakeLatestFrame();

    state->PushStdout("hello\r\nworld");
    FrameSnapshotPtr frame = WaitForFrameText(*worker, L"world");
    ok &= CheckBool("copy.frame", frame != nullptr, true);
    if (!frame || frame->screen.lines.size() < 2) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    const std::uint64_t first_line = frame->screen.lines[0].line_id;
    const std::uint64_t second_line = frame->screen.lines[1].line_id;
    ok &= CheckBool("copy.line-ids", first_line != 0 && second_line != 0,
                    true);

    const std::uint64_t generation = worker->status().generation;
    text = "sentinel";
    ok &= CheckBool("copy.single",
                    worker->CopyText(MakeRange(first_line, 0, first_line, 5),
                                     &text, &error),
                    true);
    ok &= CheckCode("copy.single.code", error.code, SessionErrorCode::kNone);
    ok &= CheckString("copy.single.text", text, "hello");
    ok &= CheckInt("copy.generation",
                   static_cast<int>(worker->status().generation),
                   static_cast<int>(generation));

    text = "sentinel";
    ok &= CheckBool("copy.multiline",
                    worker->CopyText(
                        MakeRange(first_line, 1, second_line, 3), &text,
                        &error),
                    true);
    ok &= CheckCode("copy.multiline.code", error.code,
                    SessionErrorCode::kNone);
    ok &= CheckString("copy.multiline.text", text, "ello\nwor");

    text = "sentinel";
    sutty::terminal::TextRange block =
        MakeRange(first_line, 1, second_line, 3);
    block.rectangular = true;
    ok &= CheckBool("copy.block",
                    worker->CopyText(block, &text, &error), true);
    ok &= CheckCode("copy.block.code", error.code, SessionErrorCode::kNone);
    ok &= CheckString("copy.block.text", text, "el\nor");

    text = "sentinel";
    ok &= CheckBool("copy.invalid-line",
                    worker->CopyText(MakeRange(0, 0, 1, 1), &text, &error),
                    false);
    ok &= CheckCode("copy.invalid-line.code", error.code,
                    SessionErrorCode::kInvalidArgument);
    ok &= CheckBool("copy.invalid-line.empty", text.empty(), true);

    text = "sentinel";
    ok &= CheckBool("copy.null-output",
                    worker->CopyText(MakeRange(first_line, 0, first_line, 1),
                                     nullptr, &error),
                    false);
    ok &= CheckCode("copy.null-output.code", error.code,
                    SessionErrorCode::kInvalidArgument);

    worker->RequestStop();
    ok &= CheckBool("copy.stopped", worker->WaitForStopped(kWaitMs), true);
    text = "sentinel";
    ok &= CheckBool("copy.after-stop",
                    worker->CopyText(MakeRange(first_line, 0, first_line, 1),
                                     &text, &error),
                    false);
    ok &= CheckCode("copy.after-stop.code", error.code,
                    SessionErrorCode::kStopped);
    ok &= CheckBool("copy.after-stop.empty", text.empty(), true);
    return ok;
}

bool TestCopyTimeout()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    state->block_write = true;
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("copy_timeout.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    ok &= CheckBool("copy_timeout.post",
                    worker->PostInput("a", nullptr), true);
    ok &= CheckBool("copy_timeout.blocked",
                    WaitUntil([state]() {
                        return state->Contains("write:a");
                    }),
                    true);

    const auto begin = std::chrono::steady_clock::now();
    std::string text = "sentinel";
    SessionError error;
    const bool copied =
        worker->CopyText(MakeRange(1, 0, 1, 1), &text, &error);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - begin)
                             .count();
    ok &= CheckBool("copy_timeout.result", copied, false);
    ok &= CheckCode("copy_timeout.code", error.code,
                    SessionErrorCode::kBusy);
    ok &= CheckBool("copy_timeout.empty", text.empty(), true);
    ok &= CheckBool("copy_timeout.elapsed",
                    elapsed >= 50 && elapsed < 2000, true);

    state->ReleaseWrite();
    worker->RequestStop();
    ok &= CheckBool("copy_timeout.stopped",
                    worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestCopyStopWakes()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    state->block_write = true;
    RecordingObserver observer;
    auto worker = MakeWorker(state, &observer, nullptr);
    ok &= CheckBool("copy_stop.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    (void)worker->TakeLatestFrame();

    ok &= CheckBool("copy_stop.post", worker->PostInput("a", nullptr), true);
    ok &= CheckBool("copy_stop.blocked",
                    WaitUntil([state]() {
                        return state->Contains("write:a");
                    }),
                    true);

    std::string text = "sentinel";
    SessionError error;
    bool copied = true;
    std::thread copier([&worker, &text, &error, &copied]() {
        copied = worker->CopyText(MakeRange(1, 0, 1, 1), &text, &error);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    worker->RequestStop();
    copier.join();
    ok &= CheckBool("copy_stop.result", copied, false);
    ok &= CheckCode("copy_stop.code", error.code, SessionErrorCode::kStopped);
    ok &= CheckBool("copy_stop.empty", text.empty(), true);

    state->ReleaseWrite();
    ok &= CheckBool("copy_stop.stopped", worker->WaitForStopped(kWaitMs),
                    true);
    return ok;
}

bool TestKeepAlivePolling()
{
    bool ok = true;
    BeginDiagnosticsCapture();
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker =
        MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("keepalive.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return CheckBool("keepalive.start", false, true);
    }

    // Normal idle timeouts must not be treated as a dead transport.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    ok &= CheckInt("keepalive.idle.state",
                   static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));

    // Continuous output on an active tab continues to parse and publish.
    state->PushStdout("keepalive-active\r\n");
    ok &= CheckBool(
        "keepalive.active.output",
        WaitForFrameIf(*worker,
                       [](const FrameSnapshot& frame) {
                           return SnapshotContains(frame.screen,
                                                   L"keepalive-active");
                       }) != nullptr,
        true);
    ok &= CheckInt("keepalive.active.state",
                   static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));

    // A background tab keeps polling/parsing but suppresses publications.
    worker->SetPresentationActive(false);
    state->PushStdout("keepalive-background\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ok &= CheckInt("keepalive.background.state",
                   static_cast<int>(worker->status().state),
                   static_cast<int>(SessionState::kRunning));

    // A keepalive-driven poll failure is a transport loss, never a remote
    // close. P2-07c-2 now feeds it into automatic backoff reconnect.
    state->FailPollAsKeepAlive();
    ok &= CheckBool(
        "keepalive.reconnected",
        WaitUntil([&hooks]() {
            return hooks.reconnect_last_ok.load(std::memory_order_relaxed) ==
                       1 &&
                   hooks.reconnect_attempts.load(std::memory_order_relaxed) ==
                       1;
        }),
        true);
    ok &= CheckBool("keepalive.running_after",
                    WaitForState(*worker, SessionState::kRunning), true);
    const SessionStatus status = worker->status();
    ok &= CheckReason("keepalive.reason", status.end_reason,
                      SessionEndReason::kNone);
    ok &= CheckCode("keepalive.code", status.error.code,
                    SessionErrorCode::kNone);
    ok &= CheckInt("keepalive.attempt",
                   static_cast<int>(status.reconnect_attempt), 0);
    ok &= CheckInt("keepalive.factory_after", factory_calls.load(), 2);
    ok &= CheckEndDiagnostics(
        "diag.keepalive",
        {"sutty: level=info session.start", "sutty: level=info session.running",
         "sutty: level=info session.reconnect-start attempt=1 delay_ms=1000",
         "sutty: level=info session.reconnect-attempt attempt=1",
         "sutty: level=info session.running",
         "sutty: level=info session.reconnect-success attempt=1"});
    return ok;
}

bool TestReconnectContract()
{
    bool ok = true;
    ok &= CheckWString("reconnect.state_name",
                       SessionStateName(SessionState::kReconnecting),
                       L"reconnecting");
    ok &= CheckWString("disconnected.state_name",
                       SessionStateName(SessionState::kDisconnected),
                       L"disconnected");

    SessionStatus status;
    ok &= CheckInt("reconnect.attempt_default",
                   static_cast<int>(status.reconnect_attempt), 0);
    ok &= CheckInt("reconnect.max_default",
                   static_cast<int>(status.reconnect_max_attempts), 0);
    ok &= CheckInt("reconnect.delay_default",
                   static_cast<int>(status.reconnect_next_delay_ms), 0);

    status.state = SessionState::kReconnecting;
    status.reconnect_attempt = 1;
    status.reconnect_max_attempts = 5;
    status.reconnect_next_delay_ms = 1000;
    ok &= CheckInt("reconnect.attempt_value",
                   static_cast<int>(status.reconnect_attempt), 1);
    ok &= CheckInt("reconnect.max_value",
                   static_cast<int>(status.reconnect_max_attempts), 5);
    ok &= CheckInt("reconnect.delay_value",
                   static_cast<int>(status.reconnect_next_delay_ms), 1000);
    ok &= CheckWString("reconnect.end_text_empty",
                       BuildEndReasonText(status, 80, 24).c_str(), L"");

    status.state = SessionState::kDisconnected;
    status.reconnect_attempt = 5;
    status.reconnect_next_delay_ms = 0;
    ok &= CheckInt("disconnected.attempt_value",
                   static_cast<int>(status.reconnect_attempt), 5);
    ok &= CheckWString("disconnected.end_text_empty",
                       BuildEndReasonText(status, 80, 24).c_str(), L"");
    return ok;
}

bool TestReconnectRebuild()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("reconnect_rebuild.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    ok &= CheckBool("reconnect_rebuild.start", worker->Start(nullptr), true);
    ok &= CheckBool("reconnect_rebuild.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    ok &= CheckInt("reconnect_rebuild.factory_initial",
                   factory_calls.load(), 1);

    SessionError resize_error;
    ok &= CheckBool("reconnect_rebuild.resize_post",
                    worker->PostResize(100, 30, &resize_error), true);
    ok &= CheckBool(
        "reconnect_rebuild.resize_applied",
        WaitUntil([state]() {
            return state->CountPrefix("resize:100x30") >= 1;
        }),
        true);
    FrameSnapshotPtr resized = WaitForFrameSize(*worker, 30, 100);
    ok &= CheckBool("reconnect_rebuild.resized_frame", resized != nullptr,
                    true);

    state->PushStdout("OLD-SCREEN\r\n");
    FrameSnapshotPtr old_frame = WaitForFrameText(*worker, L"OLD-SCREEN");
    ok &= CheckBool("reconnect_rebuild.old_visible", old_frame != nullptr,
                    true);
    const std::uint64_t old_generation =
        old_frame ? old_frame->generation : 0;

    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool(
        "reconnect_rebuild.completed",
        WaitUntil([&hooks]() {
            return hooks.reconnect_last_ok.load(std::memory_order_relaxed) ==
                       1 &&
                   hooks.reconnect_attempts.load(std::memory_order_relaxed) ==
                       1;
        }),
        true);
    ok &= CheckInt("reconnect_rebuild.factory_after_reconnect",
                   factory_calls.load(), 2);
    ok &= CheckInt("reconnect_rebuild.connect_count",
                   static_cast<int>(state->CountPrefix("connect_grid:")), 2);
    ok &= CheckInt("reconnect_rebuild.connect_grid",
                   static_cast<int>(state->CountPrefix(
                       "connect_grid:100x30")), 1);
    ok &= CheckInt("reconnect_rebuild.resize_count",
                   static_cast<int>(state->CountPrefix("resize:100x30")), 2);
    ok &= CheckBool("reconnect_rebuild.secret_retained",
                    hooks.auth_secrets_cleared.load(), false);
    ok &= CheckBool("reconnect_rebuild.saw_password",
                    state->saw_password.load(), true);
    ok &= CheckBool("reconnect_rebuild.running_after",
                    worker->status().state == SessionState::kRunning, true);

    FrameSnapshotPtr reconnected = WaitForFrameIf(
        *worker, [old_generation](const FrameSnapshot& frame) {
            return frame.generation > old_generation && frame.full_repaint &&
                   frame.screen.rows == 30 && frame.screen.cols == 100 &&
                   !SnapshotContains(frame.screen, L"OLD-SCREEN");
        });
    ok &= CheckBool("reconnect_rebuild.full_frame", reconnected != nullptr,
                    true);
    if (reconnected) {
        ok &= CheckInt("reconnect_rebuild.frame_rows",
                       static_cast<int>(reconnected->screen.rows), 30);
        ok &= CheckInt("reconnect_rebuild.frame_cols",
                       static_cast<int>(reconnected->screen.cols), 100);
        ok &= CheckBool("reconnect_rebuild.old_cleared",
                        SnapshotContains(reconnected->screen, L"OLD-SCREEN"),
                        false);
    }

    const std::vector<std::string> trace = state->Trace();
    const auto first_connect =
        std::find(trace.begin(), trace.end(), "connect");
    const auto second_connect =
        first_connect == trace.end()
            ? trace.end()
            : std::find(std::next(first_connect), trace.end(), "connect");
    const auto close_between =
        first_connect == trace.end() || second_connect == trace.end()
            ? trace.end()
            : std::find(first_connect, second_connect, "close");
    ok &= CheckBool("reconnect_rebuild.second_connect",
                    second_connect != trace.end(), true);
    ok &= CheckBool("reconnect_rebuild.old_closed_first",
                    close_between != trace.end(), true);

    worker->RequestStop();
    ok &= CheckBool("reconnect_rebuild.stopped",
                    worker->WaitForStopped(kWaitMs), true);
    const SessionStatus stopped = worker->status();
    ok &= CheckInt("reconnect_rebuild.state", static_cast<int>(stopped.state),
                   static_cast<int>(SessionState::kClosed));
    ok &= CheckReason("reconnect_rebuild.end_reason", stopped.end_reason,
                      SessionEndReason::kUserStop);
    ok &= CheckInt("reconnect_rebuild.close_count",
                   state->close_count.load(), 2);
    ok &= CheckBool("reconnect_rebuild.secret_cleared_after_stop",
                    hooks.auth_secrets_cleared.load(), true);
    return ok;
}

bool TestReconnectRebuildFailure()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("reconnect_fail.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    ok &= CheckBool("reconnect_fail.start", worker->Start(nullptr), true);
    ok &= CheckBool("reconnect_fail.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    state->connect_ok.store(false);
    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool("reconnect_fail.disconnected",
                    WaitForState(*worker,
                                 SessionState::kDisconnected, 5000),
                    true);
    const SessionStatus failed = worker->status();
    ok &= CheckCode("reconnect_fail.code", failed.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckReason("reconnect_fail.reason", failed.end_reason,
                      SessionEndReason::kNone);
    ok &= CheckInt("reconnect_fail.attempt", failed.reconnect_attempt, 5);
    ok &= CheckInt("reconnect_fail.max", failed.reconnect_max_attempts, 5);
    ok &= CheckInt("reconnect_fail.next_delay",
                   failed.reconnect_next_delay_ms, 0);
    ok &= CheckBool("reconnect_fail.last_ok",
                    hooks.reconnect_last_ok.load() == 0, true);
    // Worker stays alive in kDisconnected; secrets are retained until Stop.
    ok &= CheckBool("reconnect_fail.secret_retained",
                    hooks.auth_secrets_cleared.load(), false);
    ok &= CheckInt("reconnect_fail.factory_after",
                   factory_calls.load(), 6);
    ok &= CheckInt("reconnect_fail.close_count",
                   state->close_count.load(), 6);

    // P2-07d-1: a disconnected worker accepts one manual retry, resets the
    // five-attempt budget, and reuses the same worker/config immediately.
    state->connect_ok.store(true);
    SessionError manual_error;
    const bool manual_ok = worker->RequestReconnect(&manual_error);
    ok &= CheckBool("reconnect_fail.manual_request", manual_ok, true);
    ok &= CheckBool("reconnect_fail.manual_error_none",
                    manual_error.code == SessionErrorCode::kNone, true);
    ok &= CheckBool("reconnect_fail.manual_running",
                    WaitForState(*worker, SessionState::kRunning, 5000),
                    true);
    ok &= CheckInt("reconnect_fail.manual_factory",
                   factory_calls.load(), 7);
    ok &= CheckInt("reconnect_fail.manual_attempts",
                   hooks.reconnect_attempts.load(), 6);
    ok &= CheckBool("reconnect_fail.manual_secret_retained",
                    hooks.auth_secrets_cleared.load(), false);

    SessionError busy_error;
    const bool busy = worker->RequestReconnect(&busy_error);
    ok &= CheckBool("reconnect_fail.manual_running_busy", busy, false);
    ok &= CheckCode("reconnect_fail.manual_busy_code",
                    busy_error.code, SessionErrorCode::kBusy);

    worker->RequestStop();
    ok &= CheckBool("reconnect_fail.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    const SessionStatus stopped = worker->status();
    ok &= CheckReason("reconnect_fail.stop_reason", stopped.end_reason,
                      SessionEndReason::kUserStop);
    ok &= CheckBool("reconnect_fail.secret_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    return ok;
}

bool TestReconnectTerminalFailure()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("reconnect_terminal.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }

    ok &= CheckBool("reconnect_terminal.start", worker->Start(nullptr), true);
    ok &= CheckBool("reconnect_terminal.running",
                    WaitForState(*worker, SessionState::kRunning), true);
    hooks.fail_terminal_reset.store(true, std::memory_order_release);
    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool(
        "reconnect_terminal.attempted",
        WaitUntil([&hooks]() {
            return hooks.reconnect_last_ok.load(std::memory_order_relaxed) ==
                       0;
        }),
        true);
    ok &= CheckBool("reconnect_terminal.failed",
                    WaitForState(*worker, SessionState::kFailed), true);
    const SessionStatus failed = worker->status();
    ok &= CheckCode("reconnect_terminal.code", failed.error.code,
                    SessionErrorCode::kTerminalFailure);
    ok &= CheckReason("reconnect_terminal.reason", failed.end_reason,
                      SessionEndReason::kTerminalFailed);
    ok &= CheckBool("reconnect_terminal.secret_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    ok &= CheckInt("reconnect_terminal.attempts",
                   hooks.reconnect_attempts.load(), 1);
    ok &= CheckInt("reconnect_terminal.factory_after",
                   factory_calls.load(), 2);
    ok &= CheckInt("reconnect_terminal.close_count",
                   state->close_count.load(), 2);
    return ok;
}

bool TestReconnectBackoffSchedule()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("backoff.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }
    ok &= CheckBool("backoff.start", worker->Start(nullptr), true);
    ok &= CheckBool("backoff.running",
                    WaitForState(*worker, SessionState::kRunning), true);

    state->PushStdout("BACKOFF-OLD\r\n");
    FrameSnapshotPtr old_frame = WaitForFrameText(*worker, L"BACKOFF-OLD");
    ok &= CheckBool("backoff.old_frame", old_frame != nullptr, true);
    const std::uint64_t old_generation =
        old_frame ? old_frame->generation : 0;

    // Two transient failures prove the retry budget advances one attempt at a
    // time; attempt three succeeds and leaves running state.
    state->connect_failures.store(2, std::memory_order_relaxed);
    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool(
        "backoff.recovered",
        WaitUntil([&hooks]() {
            return hooks.reconnect_last_ok.load(std::memory_order_relaxed) ==
                       1 &&
                   hooks.reconnect_attempts.load(std::memory_order_relaxed) ==
                       3;
        }, 5000),
        true);
    ok &= CheckBool("backoff.running_after",
                    WaitForState(*worker, SessionState::kRunning), true);

    const SessionStatus status = worker->status();
    ok &= CheckCode("backoff.error_cleared", status.error.code,
                    SessionErrorCode::kNone);
    ok &= CheckReason("backoff.reason", status.end_reason,
                      SessionEndReason::kNone);
    ok &= CheckInt("backoff.attempt_cleared",
                   static_cast<int>(status.reconnect_attempt), 0);
    ok &= CheckInt("backoff.max_cleared",
                   static_cast<int>(status.reconnect_max_attempts), 0);
    ok &= CheckInt("backoff.delay_cleared",
                   static_cast<int>(status.reconnect_next_delay_ms), 0);
    ok &= CheckInt("backoff.factory_calls", factory_calls.load(), 4);
    ok &= CheckInt("backoff.delay_1",
                   static_cast<int>(hooks.reconnect_delays[0].load()), 1000);
    ok &= CheckInt("backoff.delay_2",
                   static_cast<int>(hooks.reconnect_delays[1].load()), 2000);
    ok &= CheckInt("backoff.delay_3",
                   static_cast<int>(hooks.reconnect_delays[2].load()), 4000);
    ok &= CheckInt("backoff.delay_4_unused",
                   static_cast<int>(hooks.reconnect_delays[3].load()), 0);
    ok &= CheckInt("backoff.delay_5_unused",
                   static_cast<int>(hooks.reconnect_delays[4].load()), 0);

    FrameSnapshotPtr recovered = WaitForFrameIf(
        *worker, [old_generation](const FrameSnapshot& frame) {
            return frame.generation > old_generation && frame.full_repaint &&
                   !SnapshotContains(frame.screen, L"BACKOFF-OLD");
        });
    ok &= CheckBool("backoff.full_reset", recovered != nullptr, true);

    worker->RequestStop();
    ok &= CheckBool("backoff.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    ok &= CheckInt("backoff.close_count", state->close_count.load(), 4);
    ok &= CheckBool("backoff.secret_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    return ok;
}

bool TestReconnectCancelDuringBackoff()
{
    bool ok = true;
    BeginDiagnosticsCapture();
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(10, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("cancel.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }
    ok &= CheckBool("cancel.start", worker->Start(nullptr), true);
    ok &= CheckBool("cancel.running",
                    WaitForState(*worker, SessionState::kRunning), true);

    state->FailPollAsKeepAlive();
    ok &= CheckBool("cancel.reconnecting",
                    WaitForState(*worker, SessionState::kReconnecting), true);
    const SessionStatus reconnecting = worker->status();
    ok &= CheckCode("cancel.loss_code", reconnecting.error.code,
                    SessionErrorCode::kSshFailure);
    ok &= CheckInt("cancel.loss_stage",
                   static_cast<int>(reconnecting.error.ssh_stage),
                   static_cast<int>(sutty::ssh::SshStage::kIo));
    ok &= CheckInt("cancel.loss_ssh_code", reconnecting.error.ssh_code, 10054);
    ok &= CheckBool(
        "cancel.loss_detail",
        reconnecting.error.detail.find(L"keepalive probe failed") !=
            std::wstring::npos,
        true);
    ok &= CheckInt("cancel.progress_attempt",
                   static_cast<int>(reconnecting.reconnect_attempt), 1);
    ok &= CheckInt("cancel.progress_delay",
                   static_cast<int>(reconnecting.reconnect_next_delay_ms),
                   1000);
    worker->RequestStop();
    ok &= CheckBool("cancel.closed",
                    WaitForState(*worker, SessionState::kClosed), true);

    const SessionStatus status = worker->status();
    ok &= CheckReason("cancel.reason", status.end_reason,
                      SessionEndReason::kUserStop);
    ok &= CheckInt("cancel.attempt_cleared",
                   static_cast<int>(status.reconnect_attempt), 0);
    ok &= CheckInt("cancel.factory_calls", factory_calls.load(), 1);
    ok &= CheckInt("cancel.attempts", hooks.reconnect_attempts.load(), 0);
    ok &= CheckBool("cancel.secret_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    ok &= CheckInt("cancel.close_count", state->close_count.load(), 1);
    ok &= CheckEndDiagnostics(
        "diag.cancel",
        {"sutty: level=info session.start", "sutty: level=info session.running",
         "sutty: level=info session.reconnect-start attempt=1 delay_ms=1000",
         "sutty: level=info session.reconnect-cancel",
         "sutty: level=info session.end reason=user-stop error=none"});
    return ok;
}

bool TestReconnectNonRetryableStage()
{
    bool ok = true;
    const auto run_stage = [](sutty::ssh::SshStage stage) {
        bool stage_ok = true;
        auto state = std::make_shared<FakeState>();
        state->connect_stage.store(static_cast<int>(stage));
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
        std::atomic<int> factory_calls{0};
        auto worker =
            MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
        stage_ok &= CheckBool("no_retry.create", worker != nullptr, true);
        if (!worker || !worker->Start(nullptr) ||
            !WaitForState(*worker, SessionState::kRunning)) {
            return CheckBool("no_retry.start", false, true);
        }
        state->connect_ok.store(false);
        hooks.reconnect_requested.store(true, std::memory_order_release);
        stage_ok &= CheckBool(
            "no_retry.failed",
            WaitUntil([&worker]() {
                return worker->status().state == SessionState::kFailed;
            }, 3000),
            true);
        const SessionStatus status = worker->status();
        stage_ok &= CheckCode("no_retry.code", status.error.code,
                               SessionErrorCode::kSshFailure);
        stage_ok &= CheckInt("no_retry.stage",
                              static_cast<int>(status.error.ssh_stage),
                              static_cast<int>(stage));
        stage_ok &= CheckInt("no_retry.attempts",
                              hooks.reconnect_attempts.load(), 1);
        stage_ok &= CheckInt("no_retry.factory_calls",
                              factory_calls.load(), 2);
        stage_ok &= CheckBool("no_retry.secret_cleared",
                               hooks.auth_secrets_cleared.load(), true);
        stage_ok &= CheckInt("no_retry.close_count",
                              state->close_count.load(), 2);
        return stage_ok;
    };

    ok &= run_stage(sutty::ssh::SshStage::kHostKeyChanged);
    ok &= run_stage(sutty::ssh::SshStage::kConfig);
    return ok;
}

bool TestDisconnectedInputAndLocalCopy()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
    std::atomic<int> factory_calls{0};
    auto worker = MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
    ok &= CheckBool("disconnected.create", worker != nullptr, true);
    if (!worker) {
        return false;
    }
    ok &= CheckBool("disconnected.start", worker->Start(nullptr), true);
    ok &= CheckBool("disconnected.running",
                    WaitForState(*worker, SessionState::kRunning), true);

    state->PushStdout("LAST-FRAME\r\n");
    FrameSnapshotPtr frame = WaitForFrameText(*worker, L"LAST-FRAME");
    ok &= CheckBool("disconnected.frame", frame != nullptr, true);
    if (!frame || frame->screen.lines.empty()) {
        return false;
    }
    const std::uint64_t first_line = frame->screen.lines[0].line_id;

    state->connect_ok.store(false);
    hooks.reconnect_requested.store(true, std::memory_order_release);
    ok &= CheckBool("disconnected.state",
                    WaitForState(*worker, SessionState::kDisconnected, 5000),
                    true);
    ok &= CheckInt("disconnected.attempts",
                   hooks.reconnect_attempts.load(), 5);

    SessionError error;
    ok &= CheckBool("disconnected.input",
                    worker->PostInput("x", &error), false);
    ok &= CheckCode("disconnected.input.code", error.code,
                    SessionErrorCode::kBusy);
    sutty::terminal::KeyEvent key;
    key.key = sutty::terminal::Key::kUp;
    ok &= CheckBool("disconnected.key", worker->PostKey(key, &error), false);
    ok &= CheckCode("disconnected.key.code", error.code,
                    SessionErrorCode::kBusy);
    sutty::terminal::MouseEvent mouse;
    mouse.action = sutty::terminal::MouseAction::kButtonDown;
    mouse.button = sutty::terminal::MouseButton::kLeft;
    ok &= CheckBool("disconnected.mouse", worker->PostMouse(mouse, &error),
                    false);
    ok &= CheckCode("disconnected.mouse.code", error.code,
                    SessionErrorCode::kBusy);
    ok &= CheckBool("disconnected.resize", worker->PostResize(100, 30, &error),
                    false);
    ok &= CheckCode("disconnected.resize.code", error.code,
                    SessionErrorCode::kBusy);

    SessionError scroll_error;
    ok &= CheckBool("disconnected.scroll",
                    worker->PostScroll(1, &scroll_error), true);
    ok &= CheckCode("disconnected.scroll.code", scroll_error.code,
                    SessionErrorCode::kNone);

    std::string text;
    ok &= CheckBool(
        "disconnected.copy",
        worker->CopyText(MakeRange(first_line, 0, first_line, 10), &text,
                         &error),
        true);
    ok &= CheckCode("disconnected.copy.code", error.code,
                    SessionErrorCode::kNone);
    ok &= CheckString("disconnected.copy.text", text, "LAST-FRAME");

    worker->RequestStop();
    ok &= CheckBool("disconnected.closed",
                    WaitForState(*worker, SessionState::kClosed), true);
    const SessionStatus stopped = worker->status();
    ok &= CheckReason("disconnected.stop_reason", stopped.end_reason,
                      SessionEndReason::kUserStop);
    ok &= CheckBool("disconnected.secret_cleared",
                    hooks.auth_secrets_cleared.load(), true);
    return ok;
}

bool TestRevealMarginClamp()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("reveal_margin.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    PushNumberedLines(*state, 0, 80);
    ok &= CheckBool("reveal_margin.frame",
                    WaitForFrameText(*worker, L"line79") != nullptr, true);
    SessionError error;
    std::uint64_t search_id = 0;
    ok &= CheckBool("reveal_margin.search_post",
                    worker->PostSearch(L"line30", &search_id, &error), true);
    SearchResultPtr result = WaitForSearchResult(*worker, search_id);
    ok &= CheckBool("reveal_margin.search_result", result != nullptr, true);
    if (!result || result->search.matches.empty()) {
        worker->RequestStop();
        (void)worker->WaitForStopped(kWaitMs);
        return false;
    }
    const std::uint64_t target_line = result->search.matches[0].line_id;
    (void)worker->TakeLatestFrame();
    std::uint64_t reveal_id = 0;
    ok &= CheckBool("reveal_margin.post",
                    worker->PostRevealLine(target_line, 100000, &error,
                                           &reveal_id),
                    true);
    RevealResult reveal = WaitForRevealResult(*worker, reveal_id);
    ok &= CheckBool("reveal_margin.ok",
                    reveal.request_id == reveal_id && reveal.ok, true);
    FrameSnapshotPtr revealed = WaitForFrameIf(
        *worker, [target_line](const FrameSnapshot& frame) {
            for (const auto& line : frame.screen.lines) {
                if (line.line_id == target_line) {
                    return true;
                }
            }
            return false;
        });
    ok &= CheckBool("reveal_margin.visible", revealed != nullptr, true);
    worker->RequestStop();
    ok &= CheckBool("reveal_margin.stopped",
                    worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestBackgroundSearchNotification()
{
    bool ok = true;
    auto state = std::make_shared<FakeState>();
    RecordingObserver observer;
    sutty::session::detail::SessionWorkerTestHooks hooks;
    hooks.publish_interval_ms.store(0);
    auto worker = MakeWorker(state, &observer, &hooks);
    ok &= CheckBool("search_bg.create", worker != nullptr, true);
    if (!worker || !worker->Start(nullptr) ||
        !WaitForState(*worker, SessionState::kRunning)) {
        return false;
    }
    PushNumberedLines(*state, 0, 40);
    ok &= CheckBool("search_bg.frame",
                    WaitForFrameText(*worker, L"line39") != nullptr, true);

    worker->SetPresentationActive(false);
    SessionError error;
    std::uint64_t background_id = 0;
    ok &= CheckBool("search_bg.background_post",
                    worker->PostSearch(L"line10", &background_id, &error),
                    true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int before_activation = observer.search_count();
    worker->SetPresentationActive(true);
    ok &= CheckBool("search_bg.activation_notify",
                    WaitUntil([&observer, before_activation]() {
                        return observer.search_count() > before_activation;
                    }),
                    true);
    SearchResultPtr background_result =
        WaitForSearchResult(*worker, background_id);
    ok &= CheckBool("search_bg.background_result",
                    background_result != nullptr, true);
    if (background_result) {
        ok &= CheckInt("search_bg.background_total",
                       static_cast<int>(
                           background_result->search.total_matches),
                       1);
    }

    const int before_active = observer.search_count();
    std::uint64_t active_id = 0;
    ok &= CheckBool("search_bg.active_post",
                    worker->PostSearch(L"line39", &active_id, &error), true);
    ok &= CheckBool("search_bg.active_notify",
                    WaitUntil([&observer, before_active]() {
                        return observer.search_count() > before_active;
                    }),
                    true);
    SearchResultPtr active_result = WaitForSearchResult(*worker, active_id);
    ok &= CheckBool("search_bg.active_result", active_result != nullptr, true);
    if (active_result) {
        ok &= CheckInt("search_bg.active_total",
                       static_cast<int>(active_result->search.total_matches),
                       1);
    }
    worker->RequestStop();
    ok &= CheckBool("search_bg.stopped", worker->WaitForStopped(kWaitMs), true);
    return ok;
}

bool TestReconnectLocalSearchReveal()
{
    bool ok = true;
    {
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.publish_interval_ms.store(0);
        hooks.reconnect_delay_scale.store(50, std::memory_order_relaxed);
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("local_search.backoff.create", worker != nullptr, true);
        if (!worker || !worker->Start(nullptr) ||
            !WaitForState(*worker, SessionState::kRunning)) {
            return false;
        }
        PushNumberedLines(*state, 0, 40);
        FrameSnapshotPtr frame = WaitForFrameText(*worker, L"line39");
        ok &= CheckBool("local_search.backoff.frame", frame != nullptr, true);
        if (!frame || frame->screen.lines.empty()) {
            worker->RequestStop();
            (void)worker->WaitForStopped(kWaitMs);
            return false;
        }
        const std::uint64_t target_line = frame->screen.lines[0].line_id;
        state->FailPoll();
        ok &= CheckBool("local_search.backoff.reconnecting",
                        WaitForState(*worker, SessionState::kReconnecting),
                        true);

        SessionError error;
        std::uint64_t search_id = 0;
        ok &= CheckBool("local_search.backoff.search_post",
                        worker->PostSearch(L"line39", &search_id, &error),
                        true);
        SearchResultPtr result = WaitForSearchResult(*worker, search_id);
        ok &= CheckBool("local_search.backoff.search_result",
                        result != nullptr, true);
        if (result) {
            ok &= CheckInt("local_search.backoff.search_total",
                           static_cast<int>(result->search.total_matches), 1);
        }
        std::uint64_t reveal_id = 0;
        ok &= CheckBool("local_search.backoff.reveal_post",
                        worker->PostRevealLine(target_line, 3, &error,
                                               &reveal_id),
                        true);
        RevealResult reveal = WaitForRevealResult(*worker, reveal_id);
        ok &= CheckBool("local_search.backoff.reveal_result",
                        reveal.request_id == reveal_id && reveal.ok, true);
        worker->RequestStop();
        ok &= CheckBool("local_search.backoff.stopped",
                        worker->WaitForStopped(kWaitMs), true);
    }

    {
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.publish_interval_ms.store(0);
        hooks.reconnect_delay_scale.store(0, std::memory_order_relaxed);
        std::atomic<int> factory_calls{0};
        auto worker =
            MakeFactoryWorker(state, &observer, &hooks, &factory_calls);
        ok &= CheckBool("local_search.disconnected.create",
                        worker != nullptr, true);
        if (!worker || !worker->Start(nullptr) ||
            !WaitForState(*worker, SessionState::kRunning)) {
            return false;
        }
        state->PushStdout("LAST-FRAME\r\n");
        FrameSnapshotPtr frame = WaitForFrameText(*worker, L"LAST-FRAME");
        ok &= CheckBool("local_search.disconnected.frame", frame != nullptr,
                        true);
        if (!frame || frame->screen.lines.empty()) {
            worker->RequestStop();
            (void)worker->WaitForStopped(kWaitMs);
            return false;
        }
        const std::uint64_t target_line = frame->screen.lines[0].line_id;
        state->connect_ok.store(false);
        hooks.reconnect_requested.store(true, std::memory_order_release);
        ok &= CheckBool(
            "local_search.disconnected.state",
            WaitForState(*worker, SessionState::kDisconnected, 5000), true);

        SessionError error;
        std::uint64_t search_id = 0;
        ok &= CheckBool("local_search.disconnected.search_post",
                        worker->PostSearch(L"LAST-FRAME", &search_id, &error),
                        true);
        SearchResultPtr result = WaitForSearchResult(*worker, search_id);
        ok &= CheckBool("local_search.disconnected.search_result",
                        result != nullptr, true);
        if (result) {
            ok &= CheckInt("local_search.disconnected.search_total",
                           static_cast<int>(result->search.total_matches), 1);
        }
        std::uint64_t reveal_id = 0;
        ok &= CheckBool("local_search.disconnected.reveal_post",
                        worker->PostRevealLine(target_line, 3, &error,
                                               &reveal_id),
                        true);
        RevealResult reveal = WaitForRevealResult(*worker, reveal_id);
        ok &= CheckBool("local_search.disconnected.reveal_result",
                        reveal.request_id == reveal_id && reveal.ok, true);
        worker->RequestStop();
        ok &= CheckBool("local_search.disconnected.stopped",
                        worker->WaitForStopped(kWaitMs), true);
    }
    return ok;
}

bool TestEndReasonText()
{
    bool ok = true;
    const wchar_t* const kSecrets[] = {
        L"hunter2", L"C:\\Users\\jm\\.ssh\\id_rsa", L"passphrase"};

    {
        SessionStatus status;
        status.state = SessionState::kClosed;
        status.end_reason = SessionEndReason::kRemoteClosed;
        ok &= CheckWString(
            "text.remote",
            sutty::session::BuildEndReasonText(status, 80, 24).c_str(),
            L"STATUS: disconnected \u2014 remote closed  grid=80x24  read-only");
    }

    {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kTransportLost;
        status.error.code = SessionErrorCode::kSshFailure;
        status.error.ssh_stage = sutty::ssh::SshStage::kTcpConnect;
        status.error.ssh_source = sutty::ssh::SshErrorSource::kWinsock;
        status.error.ssh_code = 10060;
        status.error.detail =
            L"hunter2 C:\\Users\\jm\\.ssh\\id_rsa passphrase";
        const std::wstring text =
            sutty::session::BuildEndReasonText(status, 80, 24);
        ok &= CheckWString(
            "text.transport", text.c_str(),
            L"STATUS: connection lost \u2014 cannot reach host  grid=80x24  read-only");
        for (const wchar_t* secret : kSecrets) {
            ok &= CheckBool("text.transport.no_secret",
                            text.find(secret) == std::wstring::npos, true);
        }
    }

    {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kTransportLost;
        status.error.code = SessionErrorCode::kSshFailure;
        status.error.ssh_stage = sutty::ssh::SshStage::kIo;
        status.error.ssh_source = sutty::ssh::SshErrorSource::kWinsock;
        status.error.ssh_code = 10054;
        const std::wstring text =
            sutty::session::BuildEndReasonText(status, 80, 24);
        ok &= CheckWString(
            "text.transport_io", text.c_str(),
            L"STATUS: connection lost \u2014 I/O error  grid=80x24  read-only");
    }

    {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kStartFailed;
        status.error.code = SessionErrorCode::kSshFailure;
        status.error.ssh_stage = sutty::ssh::SshStage::kAuth;
        status.error.ssh_source = sutty::ssh::SshErrorSource::kLibssh2;
        status.error.ssh_code = -18;
        status.error.detail =
            L"hunter2 C:\\Users\\jm\\.ssh\\id_rsa passphrase";
        const std::wstring status_text =
            sutty::session::BuildEndReasonText(status, 80, 24);
        ok &= CheckWString(
            "text.start", status_text.c_str(),
            L"STATUS: connect failed \u2014 authentication failed  grid=80x24");
        const std::wstring dialog =
            sutty::session::BuildStartFailureText(status);
        ok &= CheckWString(
            "text.start_dialog", dialog.c_str(),
            L"connect failed \u2014 authentication failed\n"
            L"stage=auth source=libssh2 code=-18");
        for (const wchar_t* secret : kSecrets) {
            ok &= CheckBool("text.start.no_secret",
                            status_text.find(secret) == std::wstring::npos,
                            true);
            ok &= CheckBool("text.start_dialog.no_secret",
                            dialog.find(secret) == std::wstring::npos, true);
        }
    }

    {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kTerminalFailed;
        status.error.code = SessionErrorCode::kTerminalFailure;
        status.error.detail = L"hunter2";
        ok &= CheckWString(
            "text.terminal",
            sutty::session::BuildEndReasonText(status, 80, 24).c_str(),
            L"STATUS: session failed \u2014 terminal model error  "
            L"grid=80x24  read-only");
    }

    {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kInternalFailure;
        status.error.code = SessionErrorCode::kAllocationFailure;
        ok &= CheckWString(
            "text.internal",
            sutty::session::BuildEndReasonText(status, 80, 24).c_str(),
            L"STATUS: session failed \u2014 internal error  "
            L"grid=80x24  read-only");
        ok &= CheckBool(
            "text.internal.no_dialog",
            sutty::session::BuildStartFailureText(status).empty(), true);
    }

    {
        SessionStatus status;
        status.state = SessionState::kClosed;
        status.end_reason = SessionEndReason::kUserStop;
        ok &= CheckBool("text.user_stop",
                        sutty::session::BuildEndReasonText(status, 80, 24)
                            .empty(),
                        true);
    }

    {
        SessionStatus status;
        status.state = SessionState::kRunning;
        status.end_reason = SessionEndReason::kNone;
        ok &= CheckBool("text.running",
                        sutty::session::BuildEndReasonText(status, 80, 24)
                            .empty(),
                        true);
        ok &= CheckBool(
            "text.running.no_dialog",
            sutty::session::BuildStartFailureText(status).empty(), true);
    }

    struct StageCase {
        sutty::ssh::SshStage stage;
        const wchar_t* phrase;
    };
    const StageCase cases[] = {
        {sutty::ssh::SshStage::kConfig, L"invalid configuration"},
        {sutty::ssh::SshStage::kDns, L"host not found"},
        {sutty::ssh::SshStage::kTcpConnect, L"cannot reach host"},
        {sutty::ssh::SshStage::kProxyConnect, L"cannot reach proxy"},
        {sutty::ssh::SshStage::kProxyAuth, L"proxy authentication failed"},
        {sutty::ssh::SshStage::kProxyResponse, L"proxy rejected connection"},
        {sutty::ssh::SshStage::kProxyProtocol, L"proxy protocol error"},
        {sutty::ssh::SshStage::kHandshake, L"handshake failed"},
        {sutty::ssh::SshStage::kHostKeyUnknown, L"host key is not trusted"},
        {sutty::ssh::SshStage::kHostKeyChanged, L"host key changed"},
        {sutty::ssh::SshStage::kAuth, L"authentication failed"},
        {sutty::ssh::SshStage::kDirectTcpip, L"direct-tcpip failed"},
        {sutty::ssh::SshStage::kBridge, L"bridge failed"},
        {sutty::ssh::SshStage::kChannel, L"shell channel failed"},
        {sutty::ssh::SshStage::kPty, L"shell setup failed"},
        {sutty::ssh::SshStage::kIo, L"I/O error"},
        {sutty::ssh::SshStage::kTimeout, L"connection timed out"},
        {sutty::ssh::SshStage::kClosed, L"remote closed"},
        {sutty::ssh::SshStage::kNone, L"unknown error"},
    };
    for (int i = 0; i < static_cast<int>(std::size(cases)); ++i) {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kStartFailed;
        status.error.ssh_stage = cases[i].stage;
        status.error.ssh_source = sutty::ssh::SshErrorSource::kInternal;
        status.error.ssh_code = 7;
        std::wstring expected = L"connect failed \u2014 ";
        expected += cases[i].phrase;
        expected += L"\nstage=";
        expected += sutty::ssh::SshStageName(cases[i].stage);
        expected += L" source=internal code=7";
        char label[32];
        std::snprintf(label, sizeof(label), "text.stage.%d", i);
        const std::wstring dialog =
            sutty::session::BuildStartFailureText(status);
        ok &= CheckWString(label, dialog.c_str(), expected.c_str());
    }

    struct FailureCase {
        sutty::ssh::SshStage stage;
        sutty::ssh::SshFailureKind failure;
        int code;
        const wchar_t* phrase;
    };
    const FailureCase failure_cases[] = {
        {sutty::ssh::SshStage::kDns,
         sutty::ssh::SshFailureKind::kDnsCapacity, 0,
         L"DNS resolver busy \u2014 try again later"},
        {sutty::ssh::SshStage::kTimeout,
         sutty::ssh::SshFailureKind::kDnsTimeout, 10060,
         L"DNS lookup timed out \u2014 check network or DNS settings"},
        {sutty::ssh::SshStage::kDns,
         sutty::ssh::SshFailureKind::kDnsAllocation, 0,
         L"not enough memory for DNS lookup"},
    };
    for (int i = 0; i < static_cast<int>(std::size(failure_cases)); ++i) {
        SessionStatus status;
        status.state = SessionState::kFailed;
        status.end_reason = SessionEndReason::kStartFailed;
        status.error.ssh_stage = failure_cases[i].stage;
        status.error.ssh_source = sutty::ssh::SshErrorSource::kWinsock;
        status.error.ssh_failure = failure_cases[i].failure;
        status.error.ssh_code = failure_cases[i].code;
        std::wstring expected = L"connect failed \u2014 ";
        expected += failure_cases[i].phrase;
        expected += L"\nstage=";
        expected += sutty::ssh::SshStageName(failure_cases[i].stage);
        expected += L" source=winsock code=";
        expected += std::to_wstring(failure_cases[i].code);
        char label[40];
        std::snprintf(label, sizeof(label), "text.dns_failure.%d", i);
        ok &= CheckWString(
            label, sutty::session::BuildStartFailureText(status).c_str(),
            expected.c_str());
        std::wstring status_expected =
            L"STATUS: connect failed \u2014 ";
        status_expected += failure_cases[i].phrase;
        status_expected += L"  grid=80x24";
        std::snprintf(label, sizeof(label), "text.dns_failure_status.%d", i);
        ok &= CheckWString(
            label,
            sutty::session::BuildEndReasonText(status, 80, 24).c_str(),
            status_expected.c_str());
    }

    {
        SessionStatus jump_status;
        jump_status.state = SessionState::kFailed;
        jump_status.end_reason = SessionEndReason::kStartFailed;
        jump_status.error.ssh_role = sutty::ssh::SshConnectionRole::kJump;
        jump_status.error.ssh_stage = sutty::ssh::SshStage::kAuth;
        jump_status.error.ssh_source = sutty::ssh::SshErrorSource::kLibssh2;
        jump_status.error.ssh_code = -18;
        ok &= CheckWString(
            "text.jump.role",
            sutty::session::BuildStartFailureText(jump_status).c_str(),
            L"connect failed \u2014 jump host authentication failed\n"
            L"stage=auth source=libssh2 code=-18 role=jump");
    }

    {
        SessionStatus jump_status;
        jump_status.state = SessionState::kFailed;
        jump_status.end_reason = SessionEndReason::kStartFailed;
        jump_status.error.ssh_role = sutty::ssh::SshConnectionRole::kJump;
        jump_status.error.ssh_stage = sutty::ssh::SshStage::kAuth;
        jump_status.error.ssh_source = sutty::ssh::SshErrorSource::kLibssh2;
        jump_status.error.ssh_code = -18;
        jump_status.error.ssh_jump_index = 2;
        jump_status.error.ssh_jump_count = 3;
        ok &= CheckWString(
            "text.jump.multi_location",
            sutty::session::BuildStartFailureText(jump_status).c_str(),
            L"connect failed \u2014 jump 2/3: authentication failed\n"
            L"stage=auth source=libssh2 code=-18 role=jump hop=2/3");
        ok &= CheckWString(
            "text.jump.multi_status",
            sutty::session::BuildEndReasonText(jump_status, 80, 24).c_str(),
            L"STATUS: connect failed \u2014 jump 2/3: authentication failed"
            L"  grid=80x24");
    }

    {
        SessionStatus jump_proxy_status;
        jump_proxy_status.state = SessionState::kFailed;
        jump_proxy_status.end_reason = SessionEndReason::kStartFailed;
        jump_proxy_status.error.ssh_role =
            sutty::ssh::SshConnectionRole::kJump;
        jump_proxy_status.error.ssh_stage =
            sutty::ssh::SshStage::kProxyAuth;
        jump_proxy_status.error.ssh_source =
            sutty::ssh::SshErrorSource::kProxy;
        jump_proxy_status.error.ssh_code = 407;
        jump_proxy_status.error.ssh_jump_index = 2;
        jump_proxy_status.error.ssh_jump_count = 3;
        jump_proxy_status.error.ssh_proxy_index = 2;
        jump_proxy_status.error.ssh_proxy_count = 2;
        ok &= CheckWString(
            "text.jump.proxy.multi_location",
            sutty::session::BuildStartFailureText(jump_proxy_status).c_str(),
            L"connect failed \u2014 jump 2/3 proxy 2/2: "
            L"proxy authentication failed\n"
            L"stage=proxy_auth source=proxy code=407 role=jump "
            L"hop=2/3 proxy=2/2");
    }

    {
        SessionStatus single_jump_proxy_status;
        single_jump_proxy_status.state = SessionState::kFailed;
        single_jump_proxy_status.end_reason = SessionEndReason::kStartFailed;
        single_jump_proxy_status.error.ssh_role =
            sutty::ssh::SshConnectionRole::kJump;
        single_jump_proxy_status.error.ssh_stage =
            sutty::ssh::SshStage::kProxyAuth;
        single_jump_proxy_status.error.ssh_source =
            sutty::ssh::SshErrorSource::kProxy;
        single_jump_proxy_status.error.ssh_code = 407;
        single_jump_proxy_status.error.ssh_jump_index = 1;
        single_jump_proxy_status.error.ssh_jump_count = 1;
        single_jump_proxy_status.error.ssh_proxy_index = 2;
        single_jump_proxy_status.error.ssh_proxy_count = 2;
        ok &= CheckWString(
            "text.jump.proxy.single_jump_location",
            sutty::session::BuildStartFailureText(single_jump_proxy_status)
                .c_str(),
            L"connect failed \u2014 jump 1/1 proxy 2/2: "
            L"proxy authentication failed\n"
            L"stage=proxy_auth source=proxy code=407 role=jump proxy=2/2");
        ok &= CheckWString(
            "text.jump.proxy.single_jump_status",
            sutty::session::BuildEndReasonText(single_jump_proxy_status, 80,
                                               24)
                .c_str(),
            L"STATUS: connect failed \u2014 jump 1/1 proxy 2/2: "
            L"proxy authentication failed  grid=80x24");
    }

    {
        SessionStatus single_jump_single_proxy_status;
        single_jump_single_proxy_status.state = SessionState::kFailed;
        single_jump_single_proxy_status.end_reason =
            SessionEndReason::kStartFailed;
        single_jump_single_proxy_status.error.ssh_role =
            sutty::ssh::SshConnectionRole::kJump;
        single_jump_single_proxy_status.error.ssh_stage =
            sutty::ssh::SshStage::kProxyAuth;
        single_jump_single_proxy_status.error.ssh_source =
            sutty::ssh::SshErrorSource::kProxy;
        single_jump_single_proxy_status.error.ssh_code = 407;
        single_jump_single_proxy_status.error.ssh_jump_index = 1;
        single_jump_single_proxy_status.error.ssh_jump_count = 1;
        single_jump_single_proxy_status.error.ssh_proxy_index = 1;
        single_jump_single_proxy_status.error.ssh_proxy_count = 1;
        ok &= CheckWString(
            "text.jump.proxy.single_hop_unchanged",
            sutty::session::BuildStartFailureText(
                single_jump_single_proxy_status)
                .c_str(),
            L"connect failed \u2014 jump proxy authentication failed\n"
            L"stage=proxy_auth source=proxy code=407 role=jump");
    }

    {
        SessionStatus target_via_status;
        target_via_status.state = SessionState::kFailed;
        target_via_status.end_reason = SessionEndReason::kStartFailed;
        target_via_status.error.ssh_stage = sutty::ssh::SshStage::kAuth;
        target_via_status.error.ssh_source =
            sutty::ssh::SshErrorSource::kLibssh2;
        target_via_status.error.ssh_code = -18;
        target_via_status.error.ssh_jump_count = 2;
        ok &= CheckWString(
            "text.target.via_location",
            sutty::session::BuildStartFailureText(target_via_status).c_str(),
            L"connect failed \u2014 target via 2 jumps: authentication failed\n"
            L"stage=auth source=libssh2 code=-18 via=2");
    }

    {
        SessionStatus target_proxy_status;
        target_proxy_status.state = SessionState::kFailed;
        target_proxy_status.end_reason = SessionEndReason::kStartFailed;
        target_proxy_status.error.ssh_stage =
            sutty::ssh::SshStage::kProxyResponse;
        target_proxy_status.error.ssh_source =
            sutty::ssh::SshErrorSource::kProxy;
        target_proxy_status.error.ssh_code = 502;
        target_proxy_status.error.ssh_proxy_index = 2;
        target_proxy_status.error.ssh_proxy_count = 2;
        ok &= CheckWString(
            "text.target.proxy_location",
            sutty::session::BuildStartFailureText(target_proxy_status)
                .c_str(),
            L"connect failed \u2014 target proxy 2/2: "
            L"proxy rejected connection\n"
            L"stage=proxy_response source=proxy code=502 proxy=2/2");
    }

    {
        SessionStatus jump_loss;
        jump_loss.state = SessionState::kFailed;
        jump_loss.end_reason = SessionEndReason::kTransportLost;
        jump_loss.error.ssh_role = sutty::ssh::SshConnectionRole::kJump;
        jump_loss.error.ssh_stage = sutty::ssh::SshStage::kBridge;
        ok &= CheckWString(
            "text.jump.transport_lost",
            sutty::session::BuildEndReasonText(jump_loss, 80, 24).c_str(),
            L"STATUS: connection lost \u2014 jump bridge failed"
            L"  grid=80x24  read-only");
    }

    return ok;
}

bool TestEndReasons()
{
    bool ok = true;

    ok &= CheckWString("end.name.none",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kNone), L"none");
    ok &= CheckWString("end.name.user",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kUserStop), L"user-stop");
    ok &= CheckWString("end.name.remote",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kRemoteClosed), L"remote-closed");
    ok &= CheckWString("end.name.transport",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kTransportLost), L"transport-lost");
    ok &= CheckWString("end.name.start",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kStartFailed), L"start-failed");
    ok &= CheckWString("end.name.terminal",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kTerminalFailed), L"terminal-failed");
    ok &= CheckWString("end.name.internal",
                       sutty::session::SessionEndReasonName(
                           SessionEndReason::kInternalFailure), L"internal-failure");

    // 1. UserRequestStop -> kClosed/kUserStop with an empty error.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("end.user.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr) &&
            WaitForState(*worker, SessionState::kRunning)) {
            worker->RequestStop();
            ok &= CheckBool("end.user.stopped", worker->WaitForStopped(kWaitMs),
                            true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("end.user.state", static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("end.user.reason", status.end_reason,
                              SessionEndReason::kUserStop);
            ok &= CheckCode("end.user.code", status.error.code,
                            SessionErrorCode::kNone);
            ok &= CheckEndDiagnostics(
                "diag.user",
                {"sutty: level=info session.start", "sutty: level=info session.running",
                 "sutty: level=info session.end reason=user-stop error=none"});
        } else {
            ok &= CheckBool("end.user.start", false, true);
        }
    }

    // 2. Remote EOF without a local stop -> kClosed/kRemoteClosed.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("end.remote.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr) &&
            WaitForState(*worker, SessionState::kRunning)) {
            state->SetRemoteClosed();
            ok &= CheckBool("end.remote.stopped", worker->WaitForStopped(kWaitMs),
                            true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("end.remote.state", static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("end.remote.reason", status.end_reason,
                              SessionEndReason::kRemoteClosed);
            ok &= CheckCode("end.remote.code", status.error.code,
                            SessionErrorCode::kNone);
            ok &= CheckEndDiagnostics(
                "diag.remote",
                {"sutty: level=info session.start", "sutty: level=info session.running",
                 "sutty: level=info session.end reason=remote-closed error=none"});

            // A late RequestStop must not rewrite an already terminal reason.
            worker->RequestStop();
            const SessionStatus after_stop = worker->status();
            ok &= CheckReason("end.remote.reason_after_stop",
                              after_stop.end_reason,
                              SessionEndReason::kRemoteClosed);
        } else {
            ok &= CheckBool("end.remote.start", false, true);
        }
    }

    // 3. Poll failure while running now enters automatic reconnect; the
    // transport-loss end reason is covered by the c-2 reconnect tests.
    // A start failure before kRunning remains terminal.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        state->connect_ok.store(false);
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("end.start.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr)) {
            ok &= CheckBool("end.start.failed",
                            WaitForState(*worker, SessionState::kFailed), true);
            const SessionStatus status = worker->status();
            ok &= CheckReason("end.start.reason", status.end_reason,
                              SessionEndReason::kStartFailed);
            ok &= CheckCode("end.start.code", status.error.code,
                            SessionErrorCode::kSshFailure);
            ok &= CheckEndDiagnostics(
                "diag.start",
                {"sutty: level=info session.start",
                 "sutty: level=error session.start-failed reason=start-failed stage=tcp_connect source=internal code=1",
                 "sutty: level=error session.end reason=start-failed error=ssh_failure"});
        } else {
            ok &= CheckBool("end.start.start", false, true);
        }
    }

    // 5. Terminal feed failure -> kFailed/kTerminalFailed.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.fail_terminal_feed.store(true);
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("end.terminal.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr) &&
            WaitForState(*worker, SessionState::kRunning)) {
            state->PushStdout("hello");
            ok &= CheckBool("end.terminal.failed",
                            WaitForState(*worker, SessionState::kFailed), true);
            const SessionStatus status = worker->status();
            ok &= CheckReason("end.terminal.reason", status.end_reason,
                              SessionEndReason::kTerminalFailed);
            ok &= CheckCode("end.terminal.code", status.error.code,
                            SessionErrorCode::kTerminalFailure);
            ok &= CheckInt("end.terminal.stage",
                           static_cast<int>(status.error.ssh_stage),
                           static_cast<int>(sutty::ssh::SshStage::kNone));
            ok &= CheckInt("end.terminal.ssh_source",
                           static_cast<int>(status.error.ssh_source),
                           static_cast<int>(sutty::ssh::SshErrorSource::kNone));
            ok &= CheckInt("end.terminal.ssh_code", status.error.ssh_code, 0);
            ok &= CheckInt("end.terminal.terminal_code",
                           static_cast<int>(status.error.terminal_code),
                           static_cast<int>(
                               sutty::terminal::TerminalErrorCode::kFeedRejected));
            ok &= CheckEndDiagnostics(
                "diag.terminal",
                {"sutty: level=info session.start", "sutty: level=info session.running",
                 "sutty: level=error session.terminal-failed code=feed-rejected",
                 "sutty: level=error session.end reason=terminal-failed error=terminal_failure"});
        } else {
            ok &= CheckBool("end.terminal.start", false, true);
        }
    }

    // 6. Allocation failure while running -> kFailed/kInternalFailure.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        hooks.fail_allocation.store(true);
        auto worker = MakeWorker(state, &observer, &hooks);
        ok &= CheckBool("end.internal.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr) &&
            WaitForState(*worker, SessionState::kRunning)) {
            state->PushStdout("hello");
            ok &= CheckBool("end.internal.failed",
                            WaitForState(*worker, SessionState::kFailed), true);
            const SessionStatus status = worker->status();
            ok &= CheckReason("end.internal.reason", status.end_reason,
                              SessionEndReason::kInternalFailure);
            ok &= CheckCode("end.internal.code", status.error.code,
                            SessionErrorCode::kAllocationFailure);
            ok &= CheckEndDiagnostics(
                "diag.internal",
                {"sutty: level=info session.start", "sutty: level=info session.running",
                 "sutty: level=error session.end reason=internal-failure error=allocation_failure"});
        } else {
            ok &= CheckBool("end.internal.start", false, true);
        }
    }

    // 7. Stop requested while Connect is still blocked -> kClosed/kUserStop.
    {
        BeginDiagnosticsCapture();
        auto state = std::make_shared<FakeState>();
        state->block_connect = true;
        RecordingObserver observer;
        auto worker = MakeWorker(state, &observer, nullptr);
        ok &= CheckBool("end.stop_start.create", worker != nullptr, true);
        if (worker && worker->Start(nullptr)) {
            ok &= CheckBool("end.stop_start.connect_seen",
                            WaitUntil([state]() {
                                return state->Contains("connect");
                            }),
                            true);
            worker->RequestStop();
            state->ReleaseConnect();
            ok &= CheckBool("end.stop_start.stopped",
                            worker->WaitForStopped(kWaitMs), true);
            const SessionStatus status = worker->status();
            ok &= CheckInt("end.stop_start.state",
                           static_cast<int>(status.state),
                           static_cast<int>(SessionState::kClosed));
            ok &= CheckReason("end.stop_start.reason", status.end_reason,
                              SessionEndReason::kUserStop);
            ok &= CheckEndDiagnostics(
                "diag.stop_start",
                {"sutty: level=info session.start",
                 "sutty: level=info session.end reason=user-stop error=none"});
        } else {
            ok &= CheckBool("end.stop_start.start", false, true);
        }
    }

    return ok;
}

bool TestBridgeFailureWaitBudget()
{
    bool ok = true;
    using sutty::session::detail::BridgeFailureWaitSliceMs;
    using sutty::session::detail::kBridgeFailureWaitBudgetMs;
    ok &= CheckInt("bridge_wait.budget", kBridgeFailureWaitBudgetMs, 500);
    ok &= CheckInt("bridge_wait.single", BridgeFailureWaitSliceMs(500, 1),
                   500);
    ok &= CheckInt("bridge_wait.four", BridgeFailureWaitSliceMs(500, 4),
                   125);
    ok &= CheckInt("bridge_wait.three_remaining",
                   BridgeFailureWaitSliceMs(500, 3), 166);
    ok &= CheckInt("bridge_wait.zero_bridges", BridgeFailureWaitSliceMs(500, 0),
                   0);
    ok &= CheckInt("bridge_wait.zero_budget", BridgeFailureWaitSliceMs(0, 4),
                   0);
    ok &= CheckInt("bridge_wait.negative_budget",
                   BridgeFailureWaitSliceMs(-5, 4), 0);
    ok &= CheckInt("bridge_wait.sub_millisecond_budget",
                   BridgeFailureWaitSliceMs(3, 4), 0);

    // Worst case: every bridge consumes its full slice. The total must never
    // exceed the shared 500 ms budget for any jump count.
    for (std::size_t count = 1; count <= 5; ++count) {
        int budget = static_cast<int>(kBridgeFailureWaitBudgetMs);
        int total = 0;
        for (std::size_t remaining = count; remaining > 0; --remaining) {
            const int slice = static_cast<int>(
                BridgeFailureWaitSliceMs(budget, remaining));
            total += slice;
            budget -= slice;
        }
        const std::string label =
            "bridge_wait.total_" + std::to_string(count);
        ok &= CheckBool(label.c_str(), total <= 500, true);
        if (count == 4) {
            ok &= CheckInt("bridge_wait.total_four", total, 500);
        }
    }

    // Early bridge completion leaves the unused budget available to the
    // remaining bridges instead of being lost to the finished bridge.
    ok &= CheckInt("bridge_wait.early_finish", BridgeFailureWaitSliceMs(499, 3),
                   166);
    return ok;
}

bool TestRc04UnsupportedShapes()
{
    bool ok = true;
    auto run_case = [&](sutty::ssh::SshSessionConfig config, const char* label) {
        auto state = std::make_shared<FakeState>();
        RecordingObserver observer;
        sutty::session::detail::SessionWorkerTestHooks hooks;
        auto worker = sutty::session::detail::CreateSessionWorkerWithSshSession(
            std::move(config), std::make_unique<FakeSshSession>(state),
            &observer, &hooks);
        const std::string prefix(label);
        ok &= CheckBool((prefix + ".create").c_str(), worker != nullptr, true);
        if (!worker) {
            return;
        }
        ok &= CheckBool((prefix + ".start_rejected").c_str(),
                        !worker->Start(nullptr), true);
        const SessionStatus status = worker->status();
        ok &= CheckCode((prefix + ".code").c_str(), status.error.code,
                        SessionErrorCode::kInvalidArgument);
        ok &= CheckInt((prefix + ".stage").c_str(),
                       static_cast<int>(status.error.ssh_stage),
                       static_cast<int>(sutty::ssh::SshStage::kConfig));
        ok &= CheckInt((prefix + ".source").c_str(),
                       static_cast<int>(status.error.ssh_source),
                       static_cast<int>(sutty::ssh::SshErrorSource::kConfig));
        ok &= CheckInt((prefix + ".ssh_code").c_str(), status.error.ssh_code,
                       87);  // ERROR_INVALID_PARAMETER
        ok &= CheckBool((prefix + ".secret_cleared").c_str(),
                        hooks.auth_secrets_cleared.load(), true);
        ok &= CheckBool((prefix + ".stopped").c_str(),
                        worker->WaitForStopped(kWaitMs), true);
    };

    auto add_jump = [](sutty::ssh::SshSessionConfig& config,
                       const wchar_t* host) {
        config.jumps.emplace_back();
        auto& jump = config.jumps.back();
        jump.endpoint.host = host;
        jump.endpoint.port = 22;
        jump.endpoint.user = L"jumper";
        jump.auth.method = sutty::ssh::SshAuthMethod::kPassword;
        jump.auth.password = L"jump-secret";
    };
    auto add_proxy = [](sutty::ssh::SshProxyChainConfig& chain,
                        sutty::ssh::SshProxyType type, std::uint16_t port) {
        chain.proxies.emplace_back();
        auto& proxy = chain.proxies.back();
        proxy.type = type;
        proxy.host = L"127.0.0.1";
        proxy.port = port;
    };

    {
        auto config = MakeConfig();
        for (int i = 0; i < 5; ++i) {
            add_jump(config, L"jump.test");
        }
        run_case(std::move(config), "rc04.five_jumps");
    }
    {
        auto config = MakeConfig();
        add_jump(config, L"jump1.test");
        add_jump(config, L"jump2.test");
        add_proxy(config.endpoint.proxy_chain,
                  sutty::ssh::SshProxyType::kSocks5, 1080);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  sutty::ssh::SshProxyType::kSocks5, 1081);
        add_proxy(config.jumps[0].endpoint.proxy_chain,
                  sutty::ssh::SshProxyType::kHttpConnect, 3128);
        add_proxy(config.jumps[1].endpoint.proxy_chain,
                  sutty::ssh::SshProxyType::kSocks5, 1082);
        add_proxy(config.jumps[1].endpoint.proxy_chain,
                  sutty::ssh::SshProxyType::kHttpConnect, 3129);
        run_case(std::move(config), "rc04.five_proxies");
    }
    return ok;
}

}  // namespace

int main()
{
    bool ok = true;
    BeginDiagnosticsCapture();
    ok &= TestCapacityContract();
    ok &= TestStartupAndSecrets();
    ok &= TestStartFailures();
    ok &= TestRc04UnsupportedShapes();
    ok &= TestBridgeFailureWaitBudget();
    ok &= TestProxyStageDiagnostics();
    ok &= TestStartSetupFailuresClearSecrets();
    ok &= TestStartEarlyStop();
    ok &= TestInputAndFrame();
    ok &= TestFrameNotificationRetry();
    ok &= TestTerminalResponses();
    ok &= TestKeyInput();
    ok &= TestMouseInput();
    ok &= TestStaleInputAfterResize();
    ok &= TestQueueLimits();
    ok &= TestResize();
    ok &= TestModelResizeFailure();
    ok &= TestScrollView();
    ok &= TestSearchAndReveal();
    ok &= TestRemoteHistory();
    ok &= TestTmuxStateParser();
    ok &= TestTmuxStateProbe();
    ok &= TestCdDirectoryPrediction();
    ok &= TestCdDirectoryCacheAndCleanup();
    ok &= TestScrollAltScreen();
    ok &= TestCopyText();
    ok &= TestCopyTimeout();
    ok &= TestCopyStopWakes();
    ok &= TestPublishThrottle();
    ok &= TestFinalFrameForced();
    ok &= TestFinalFrameWithFullMailbox();
    ok &= TestMailboxBackpressure();
    ok &= TestPresentationInactive();
    ok &= TestPresentationMailbox();
    ok &= TestPresentationBackgroundFinal();
    ok &= TestStopPriority();
    ok &= TestDestructorStops();
    ok &= TestUnstartedDestructorClearsSecrets();
    ok &= TestEndReasons();
    ok &= TestKeepAlivePolling();
    ok &= TestReconnectContract();
    const bool reconnect_rebuild_ok = TestReconnectRebuild();
    ok &= reconnect_rebuild_ok;
    const bool reconnect_failure_ok = TestReconnectRebuildFailure();
    ok &= reconnect_failure_ok;
    const bool reconnect_terminal_ok = TestReconnectTerminalFailure();
    ok &= reconnect_terminal_ok;
    const bool backoff_ok = TestReconnectBackoffSchedule();
    ok &= backoff_ok;
    const bool cancel_ok = TestReconnectCancelDuringBackoff();
    ok &= cancel_ok;
    const bool no_retry_ok = TestReconnectNonRetryableStage();
    ok &= no_retry_ok;
    const bool disconnected_ok = TestDisconnectedInputAndLocalCopy();
    ok &= disconnected_ok;
    ok &= TestRevealMarginClamp();
    ok &= TestBackgroundSearchNotification();
    ok &= TestReconnectLocalSearchReveal();
    ok &= TestEndReasonText();
    std::printf("session_worker_contract startup=%d input=%d response=%d "
                "key_input=%d mouse_input=%d queue=%d resize=%d scroll=%d alt=%d copy=%d "
                "publish=%d mailbox=%d presentation=%d presentation_mailbox=%d "
                "presentation_final=%d stop=%d end_reasons=%d keepalive=%d reconnect=%d "
                "reconnect_rebuild=%d reconnect_failure=%d reconnect_terminal=%d "
                "end_text=%d stale_input=%d exit=%d\n",
                ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0,
                ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0,
                ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0,
                ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0, ok ? 1 : 0,
                reconnect_rebuild_ok ? 1 : 0, reconnect_failure_ok ? 1 : 0,
                reconnect_terminal_ok ? 1 : 0,
                ok ? 1 : 0, ok ? 1 : 0, ok ? 0 : 1);
    std::printf("session_worker_contract_c2 backoff=%d cancel=%d no_retry=%d "
                "disconnected=%d end_text=%d exit=%d\n",
                backoff_ok ? 1 : 0, cancel_ok ? 1 : 0,
                no_retry_ok ? 1 : 0, disconnected_ok ? 1 : 0,
                ok ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
