// P2-06d: opt-in real eight-session AppWindow acceptance. The deterministic
// view-selection suite owns capacity/presentation contracts; this test proves
// eight direct SessionWorkers can connect, stay background-readable beyond
// two publication windows, survive twenty tab switches, and release resources
// on window close. Missing SUTTY_TEST_MULTI_SESSION=1 is an explicit skip
// (exit code 77, surfaced as Skipped via CTest SKIP_RETURN_CODE).
//
// The window stays hidden so host/Win7 runs do not steal focus. A separate
// product smoke covers visible rendering.

#include "app_window.h"
#include "clipboard.h"
#include "net_deadline.h"
#include "resource_sampler.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using sutty::AppWindow;

constexpr std::size_t kSessionCount = 8;
constexpr std::size_t kSwitchCount = 20;
constexpr std::size_t kReconnectSwitchCount = 8;
constexpr unsigned kBackgroundLineCount = 80;
constexpr unsigned kSwitchTimeoutMs = 12000;
constexpr unsigned kReadyTimeoutMs = 25000;
constexpr unsigned kBreakTimeoutMs = 15000;
constexpr unsigned kReconnectTimeoutMs = 45000;
constexpr std::uint64_t kPrivateBudgetBytes =
    200ull * 1024ull * 1024ull;
constexpr double kIdleCpuBudgetPercent = 5.0;

double ProcessCpuSeconds() {
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel,
                        &user) == FALSE) {
        return -1.0;
    }
    ULARGE_INTEGER kernel_time{};
    ULARGE_INTEGER user_time{};
    kernel_time.LowPart = kernel.dwLowDateTime;
    kernel_time.HighPart = kernel.dwHighDateTime;
    user_time.LowPart = user.dwLowDateTime;
    user_time.HighPart = user.dwHighDateTime;
    return static_cast<double>(kernel_time.QuadPart + user_time.QuadPart) /
           10000000.0;
}

std::size_t g_host_key_prompt_calls = 0;

bool AcceptHostKeyPrompt(HWND, const sutty::ssh::HostKeyInfo&) {
    ++g_host_key_prompt_calls;
    return true;
}

class NullClipboard final : public sutty::Clipboard {
public:
    sutty::ClipboardReadResult ReadText(HWND, std::wstring* text,
                                        std::wstring* error,
                                        std::size_t) override {
        if (text != nullptr) {
            text->clear();
        }
        if (error != nullptr) {
            error->clear();
        }
        return sutty::ClipboardReadResult::kUnavailable;
    }

    bool WriteText(HWND, std::wstring_view, std::wstring* error) override {
        if (error != nullptr) {
            error->clear();
        }
        return false;
    }
};

enum class ConfigResult {
    kOk,
    kMissing,
    kInvalid,
};

std::wstring Environment(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    const DWORD written =
        GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    value.resize(written);
    return value;
}

bool EnvironmentFlag(const wchar_t* name) {
    const std::wstring value = Environment(name);
    return value == L"1" || value == L"true" || value == L"TRUE";
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int bytes = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
        bytes, nullptr, nullptr);
    return result;
}

bool ParsePort(const std::wstring& text, std::uint16_t* port) {
    if (text.empty() || port == nullptr) {
        return false;
    }
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (end == text.c_str() || end == nullptr || *end != L'\0' ||
        value == 0 || value > 65535) {
        return false;
    }
    *port = static_cast<std::uint16_t>(value);
    return true;
}

ConfigResult LoadConfig(sutty::ssh::SshSessionConfig* config,
                        std::string* reason) {
    if (config == nullptr || reason == nullptr) {
        return ConfigResult::kInvalid;
    }

    const std::wstring host = Environment(L"SUTTY_TEST_SSH_HOST");
    const std::wstring user = Environment(L"SUTTY_TEST_SSH_USER");
    const std::wstring key = Environment(L"SUTTY_TEST_SSH_KEY");
    if (host.empty() || user.empty() || key.empty()) {
        *reason = "missing SUTTY_TEST_SSH_HOST/USER/KEY";
        return ConfigResult::kMissing;
    }

    std::uint16_t port = 22;
    const std::wstring port_text = Environment(L"SUTTY_TEST_SSH_PORT");
    if (!port_text.empty() && !ParsePort(port_text, &port)) {
        *reason = "invalid SUTTY_TEST_SSH_PORT";
        return ConfigResult::kInvalid;
    }

    config->endpoint.host = host;
    config->endpoint.port = port;
    config->endpoint.user = user;
    // R2b: make a frozen sshd surface as a keepalive/transport loss within
    // the test budget. Production defaults remain unchanged.
    config->endpoint.keepalive.idle_ms = 1000;
    config->endpoint.keepalive.interval_ms = 1000;
    config->endpoint.keepalive.retry_count = 3;
    config->terminal.term = L"xterm-256color";
    config->auth.method = sutty::ssh::SshAuthMethod::kPublicKey;
    config->auth.private_key_path = key;
    config->auth.public_key_path =
        Environment(L"SUTTY_TEST_SSH_KEY_PUB");
    config->auth.passphrase =
        Environment(L"SUTTY_TEST_SSH_KEY_PASSPHRASE");
    return ConfigResult::kOk;
}

void PumpOnce() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
        if (message.message == WM_QUIT) {
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

bool PumpOneMessage() {
    MSG message{};
    if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) == FALSE) {
        return false;
    }
    if (message.message != WM_QUIT) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return true;
}

template <typename Predicate>
bool WaitFor(HWND hwnd, Predicate predicate, unsigned timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if (predicate()) {
            return true;
        }
        if (hwnd == nullptr || IsWindow(hwnd) == FALSE ||
            GetTickCount64() >= deadline) {
            return false;
        }
        PumpOnce();
        Sleep(5);
    }
}

void PumpFor(HWND hwnd, unsigned duration_ms) {
    const ULONGLONG deadline = GetTickCount64() + duration_ms;
    while (GetTickCount64() < deadline && hwnd != nullptr &&
           IsWindow(hwnd) != FALSE) {
        PumpOnce();
        Sleep(5);
    }
}

bool WaitForNewFrame(AppWindow& window, HWND hwnd, std::uint64_t baseline,
                     unsigned timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < deadline) {
        if (window.session_frame_generation_for_testing() > baseline) {
            return true;
        }
        if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
            return false;
        }
        if (!PumpOneMessage()) {
            Sleep(5);
        }
    }
    return window.session_frame_generation_for_testing() > baseline;
}

bool SnapshotContains(const AppWindow& window, std::wstring_view needle) {
    const auto& snapshot = window.text_snapshot_for_testing();
    std::wstring text;
    for (const auto& row : snapshot.rows) {
        for (const auto& cell : row.cells) {
            text += cell.cluster;
        }
        text.push_back(L'\n');
    }
    return text.find(needle) != std::wstring::npos;
}

void SendText(HWND hwnd, std::string_view text) {
    for (const char value : text) {
        SendMessageW(hwnd, WM_CHAR,
                     static_cast<WPARAM>(
                         static_cast<unsigned char>(value)),
                     1);
    }
}

void PrintStatus(const AppWindow& window) {
    const std::string status = Narrow(window.status_text_for_testing());
    std::printf("app_window_multi_session status=%s\n", status.c_str());
}

void PrintSnapshot(const AppWindow& window) {
    const auto& snapshot = window.text_snapshot_for_testing();
    std::printf("app_window_multi_session snapshot rows=%zu\n",
                snapshot.rows.size());
    for (const auto& row : snapshot.rows) {
        std::wstring text;
        for (const auto& cell : row.cells) {
            text += cell.cluster;
        }
        std::printf("app_window_multi_session row=%s\n", Narrow(text).c_str());
    }
    std::printf(
        "app_window_multi_session scroll max=%d target=%d pending=%d "
        "generation=%llu\n",
        window.scroll_max_offset_for_testing(),
        window.scroll_target_offset_for_testing(),
        window.scroll_target_pending_for_testing() ? 1 : 0,
        static_cast<unsigned long long>(
            window.session_frame_generation_for_testing()));
}

std::wstring SessionMarker(std::size_t index) {
    return L"SUTTY_D_S" + std::to_wstring(index + 1) + L"_READY";
}

std::string SessionMarkerCommand(std::size_t index) {
    return "printf 'SUTTY_D_%s_READY\\n' S" +
           std::to_string(index + 1) + "\r";
}

std::wstring ReconnectMarker(std::size_t index) {
    return L"SUTTY_R_S" + std::to_wstring(index + 1) + L"_READY";
}

std::string ReconnectMarkerCommand(std::size_t index) {
    return "printf 'SUTTY_R_%s_READY\\n' S" +
           std::to_string(index + 1) + "\r";
}

// Freezing each per-session sshd keeps the TCP socket open but stops SSH
// keepalive replies, so the worker sees a real transport loss and reconnects.
// The PID file lets a reconnected session kill the frozen old process.
constexpr char kBreakCommand[] =
    "echo $PPID > /tmp/sutty-r2b-$PPID.pid; kill -STOP $PPID\r";
constexpr char kCleanupCommand[] =
    "for f in /tmp/sutty-r2b-*.pid; do kill -9 $(cat \"$f\") 2>/dev/null; "
    "rm -f \"$f\"; done\r";

std::wstring BackgroundMarker(unsigned line) {
    wchar_t buffer[32]{};
    std::swprintf(buffer, std::size(buffer), L"SUTTY_D_BG_%03u", line);
    return buffer;
}

std::string BackgroundCommand() {
    return "sleep 1; for i in $(seq 1 " +
           std::to_string(kBackgroundLineCount) +
           "); do printf 'SUTTY_D_BG_%03d\\n' \"$i\"; sleep 0.05; done\r";
}

std::wstring FloodMarker(std::size_t index) {
    wchar_t buffer[32]{};
    std::swprintf(buffer, std::size(buffer), L"SUTTY_FL_DONE_%zu", index);
    return buffer;
}

std::string FloodCommand(std::size_t index, std::size_t bytes_per_session) {
    return "yes SUTTY_FLOOD | head -c " + std::to_string(bytes_per_session) +
           "; printf 'SUTTY_FL_DONE_" + std::to_string(index) + "\\n'\r";
}

void StopWindow(HWND hwnd) {
    if (hwnd != nullptr && IsWindow(hwnd) != FALSE) {
        DestroyWindow(hwnd);
    }
}

}  // namespace

int main() {
    SetProcessDPIAware();
    const sutty::test::ProcessResourceSample resource_start =
        sutty::test::SampleProcessResources();

    if (!EnvironmentFlag(L"SUTTY_TEST_MULTI_SESSION")) {
        // AUD-19: exit 77 matches SKIP_RETURN_CODE so CTest reports Skipped
        // instead of a fake PASS; never print exit=0 on the skip path.
        std::printf(
            "app_window_multi_session skip=1 enabled=0 reason=missing_env\n");
        return 77;
    }

    unsigned flood_mb = 0;
    const std::wstring flood_text = Environment(L"SUTTY_TEST_FLOOD_MB");
    if (!flood_text.empty()) {
        try {
            flood_mb = static_cast<unsigned>(std::stoul(flood_text));
        } catch (...) {
            std::printf(
                "app_window_multi_session invalid=SUTTY_TEST_FLOOD_MB exit=1\n");
            return 1;
        }
        if (flood_mb > 64) {
            std::printf(
                "app_window_multi_session flood_mb=%u max=64 exit=1\n",
                flood_mb);
            return 1;
        }
    }
    const bool flood_requested = flood_mb > 0;

    sutty::ssh::SshSessionConfig base_config;
    std::string config_reason;
    const ConfigResult config_result =
        LoadConfig(&base_config, &config_reason);
    if (config_result != ConfigResult::kOk) {
        std::printf(
            "app_window_multi_session enabled=1 config=%s exit=1\n",
            config_reason.c_str());
        return 1;
    }
    base_config.ClearSecrets();

    auto clipboard = std::make_unique<NullClipboard>();
    AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false,
        std::move(clipboard));
    if (!window.Create(SW_HIDE)) {
        std::printf(
            "app_window_multi_session enabled=1 create=0 exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    g_host_key_prompt_calls = 0;

    std::vector<std::uint32_t> tab_ids;
    tab_ids.reserve(kSessionCount);
    bool sessions_ready = true;
    std::size_t ready_count = 0;
    for (std::size_t index = 0; index < kSessionCount; ++index) {
        sutty::session::SessionError start_error;
        sutty::ssh::SshSessionConfig config;
        if (LoadConfig(&config, &config_reason) != ConfigResult::kOk) {
            std::printf(
                "app_window_multi_session config=%s exit=1\n",
                config_reason.c_str());
            sessions_ready = false;
            break;
        }
        if (!window.StartSession(std::move(config), &start_error)) {
            std::printf(
                "app_window_multi_session start=%zu code=%d detail=%s "
                "exit=1\n",
                index + 1, static_cast<int>(start_error.code),
                Narrow(start_error.detail).c_str());
            sessions_ready = false;
            break;
        }
        const std::uint32_t id = window.active_tab_id_for_testing();
        if (id == 0 ||
            std::find(tab_ids.begin(), tab_ids.end(), id) != tab_ids.end()) {
            std::printf(
                "app_window_multi_session duplicate_tab id=%u exit=1\n",
                id);
            sessions_ready = false;
            break;
        }
        tab_ids.push_back(id);

        if (!WaitFor(
                window.hwnd(),
                [&window] {
                    return window.has_received_screen_snapshot_for_testing();
                },
                kReadyTimeoutMs)) {
            PrintStatus(window);
            std::printf(
                "app_window_multi_session session=%zu frame=0 exit=1\n",
                index + 1);
            sessions_ready = false;
            break;
        }
        const std::wstring marker = SessionMarker(index);
        SendText(window.hwnd(), SessionMarkerCommand(index));
        if (!WaitFor(
                window.hwnd(),
                [&window, &marker] { return SnapshotContains(window, marker); },
                kSwitchTimeoutMs)) {
            PrintStatus(window);
            std::printf(
                "app_window_multi_session session=%zu marker=0 exit=1\n",
                index + 1);
            sessions_ready = false;
            break;
        }
        ++ready_count;
    }

    const bool live_count_ok =
        sessions_ready && window.live_session_count_for_testing() ==
                               kSessionCount;
    const std::size_t live_count_at_ready =
        window.live_session_count_for_testing();
    const sutty::test::ProcessResourceSample resource_ready =
        sutty::test::SampleProcessResources();

    double idle_cpu_percent = -1.0;
    if (live_count_ok) {
        const double cpu_before = ProcessCpuSeconds();
        const ULONGLONG wall_before = GetTickCount64();
        PumpFor(window.hwnd(), 2000);
        const double cpu_after = ProcessCpuSeconds();
        const ULONGLONG wall_after = GetTickCount64();
        const double wall_seconds =
            static_cast<double>(wall_after - wall_before) / 1000.0;
        if (cpu_before >= 0.0 && cpu_after >= cpu_before &&
            wall_seconds > 0.0) {
            idle_cpu_percent =
                (cpu_after - cpu_before) * 100.0 / wall_seconds;
        }
    }

    // This opt-in eight-tab matrix remains a real-SSH lower-bound regression.
    // The 32-session global cap (8 tabs x 4 panes) is covered by
    // sutty_app_window_32_sessions and view_selection session_capacity.
    const bool capacity_ok = live_count_ok;

    // Put one connected tab in the background while it emits sustained
    // output. The command sleeps before emitting and then paces one line every
    // 50ms, so the background worker must keep reading across several frame
    // publication windows instead of stopping at the two-frame mailbox limit.
    bool background_ok = false;
    bool switch_ok = false;
    std::size_t switch_count = 0;
    bool flood_ok = true;
    std::size_t flood_bytes = 0;
    std::size_t flood_done = 0;
    std::uint64_t flood_elapsed_ms = 0;
    std::uint64_t flood_start_ms = 0;
    bool flood_seen[kSessionCount]{};
    if (live_count_ok && capacity_ok) {
        const bool activate_first =
            window.ActivateSessionTabForTesting(tab_ids[0]);
        const std::wstring first_marker = SessionMarker(0);
        const bool first_ready =
            activate_first &&
            WaitFor(
                window.hwnd(),
                [&window, &first_marker] {
                    return SnapshotContains(window, first_marker);
                },
                kSwitchTimeoutMs);
        if (first_ready) {
            SendText(window.hwnd(), BackgroundCommand());
            const bool command_ack = WaitFor(
                window.hwnd(),
                [&window] {
                    return SnapshotContains(window, L"sleep 1; for i in");
                },
                kSwitchTimeoutMs);
            // Record the tab's applied generation while it is still active.
            // Any later increment must come from the activation full frame,
            // not from a background publish (which b-1 suppresses).
            const std::uint64_t generation_before_background =
                window.session_frame_generation_for_testing();
            const bool activate_second =
                command_ack &&
                window.ActivateSessionTabForTesting(tab_ids[1]);
            const std::wstring second_marker = SessionMarker(1);
            const bool second_ready =
                activate_second &&
                WaitFor(
                    window.hwnd(),
                    [&window, &second_marker] {
                        return SnapshotContains(window, second_marker);
                    },
                    kSwitchTimeoutMs);
            if (second_ready) {
                // 1s initial delay + 80*50ms lines; stay on tab 2 while tab 1
                // produces the output.
                PumpFor(window.hwnd(), 7000);
                const bool return_first =
                    window.ActivateSessionTabForTesting(tab_ids[0]);
                // The first frame applied after activation was built from the
                // terminal state the background worker had already reached.
                // Waiting for a later frame would let a stalled worker resume
                // reading and hide the two-frame mailbox defect this test
                // guards.
                const bool first_new_frame =
                    return_first &&
                    (window.session_frame_generation_for_testing() >
                         generation_before_background ||
                     WaitForNewFrame(window, window.hwnd(),
                                    generation_before_background,
                                    kSwitchTimeoutMs));
                background_ok =
                    first_new_frame &&
                    SnapshotContains(window, BackgroundMarker(
                                               kBackgroundLineCount));
                if (!background_ok) {
                    PrintStatus(window);
                    PrintSnapshot(window);
                    std::printf(
                        "app_window_multi_session command_ack=%d "
                        "first_frame=%d background_frame=0 exit=1\n",
                        command_ack ? 1 : 0, first_new_frame ? 1 : 0);
                }
            }
        }

        if (background_ok && flood_requested) {
            flood_bytes = static_cast<std::size_t>(flood_mb) * 1024u * 1024u;
            const std::size_t per_session = flood_bytes / kSessionCount;
            flood_start_ms = GetTickCount64();
            for (std::size_t index = 0; index < kSessionCount; ++index) {
                if (!window.ActivateSessionTabForTesting(tab_ids[index])) {
                    flood_ok = false;
                    break;
                }
                SendText(window.hwnd(), FloodCommand(index, per_session));
            }
        }

        if (background_ok) {
            switch_ok = true;
            for (std::size_t index = 0; index < kSwitchCount; ++index) {
                const std::size_t target = index % kSessionCount;
                if (!window.ActivateSessionTabForTesting(tab_ids[target])) {
                    switch_ok = false;
                    break;
                }
                const std::wstring expected =
                    flood_requested
                        ? FloodMarker(target)
                        : (target == 0
                               ? BackgroundMarker(kBackgroundLineCount)
                               : SessionMarker(target));
                if (!WaitFor(
                        window.hwnd(),
                        [&window, &expected] {
                            return SnapshotContains(window, expected);
                        },
                        kSwitchTimeoutMs)) {
                    PrintStatus(window);
                    std::printf(
                        "app_window_multi_session switch=%zu target=%zu "
                        "frame=0 exit=1\n",
                        index + 1, target + 1);
                    switch_ok = false;
                    break;
                }
                ++switch_count;
                if (flood_requested) {
                    flood_seen[target] = true;
                }
            }
        }
    }

    if (flood_requested) {
        flood_elapsed_ms =
            flood_start_ms == 0 ? 0 : GetTickCount64() - flood_start_ms;
        for (std::size_t index = 0; index < kSessionCount; ++index) {
            if (flood_seen[index]) {
                ++flood_done;
            }
        }
        flood_ok = flood_ok && switch_ok && flood_done == kSessionCount;
    }

    const sutty::test::ProcessResourceSample resource_output =
        sutty::test::SampleProcessResources();
    const sutty::test::ProcessResourceSample resource_flood =
        sutty::test::SampleProcessResources();

    // R2b: break every live transport and prove the same eight tabs reconnect
    // and accept new input. The command kills only each session's sshd parent,
    // so every worker sees a real EOF instead of a synthetic test hook.
    bool reconnect_ok = false;
    std::size_t reconnect_break_count = 0;
    std::size_t reconnect_count = 0;
    std::size_t reconnect_switch_count = 0;
    unsigned reconnect_attempt_max = 0;
    if (switch_ok) {
        for (std::size_t index = 0; index < kSessionCount; ++index) {
            if (!window.ActivateSessionTabForTesting(tab_ids[index])) {
                break;
            }
            SendText(window.hwnd(), kBreakCommand);
        }

        bool broken[kSessionCount]{};
        const ULONGLONG break_deadline =
            GetTickCount64() + kBreakTimeoutMs;
        while (GetTickCount64() < break_deadline) {
            bool all_broken = true;
            for (std::size_t index = 0; index < kSessionCount; ++index) {
                if (broken[index]) {
                    continue;
                }
                const auto status =
                    window.session_status_for_tab_testing(tab_ids[index]);
                if (status.state != sutty::session::SessionState::kRunning &&
                    status.state != sutty::session::SessionState::kStarting) {
                    broken[index] = true;
                    ++reconnect_break_count;
                } else {
                    all_broken = false;
                }
            }
            if (all_broken) {
                break;
            }
            PumpOnce();
            Sleep(5);
        }

        if (reconnect_break_count == kSessionCount) {
            reconnect_ok = true;
            for (std::size_t index = 0; index < kSessionCount; ++index) {
                const std::uint32_t id = tab_ids[index];
                const bool reconnected = WaitFor(
                    window.hwnd(),
                    [&window, id, &reconnect_attempt_max] {
                        const auto status =
                            window.session_status_for_tab_testing(id);
                        reconnect_attempt_max = std::max(
                            reconnect_attempt_max,
                            static_cast<unsigned>(status.reconnect_attempt));
                        return status.state ==
                                   sutty::session::SessionState::kRunning &&
                               window.session_input_enabled_for_tab_testing(id);
                    },
                    kReconnectTimeoutMs);
                if (!reconnected) {
                    PrintStatus(window);
                    std::printf(
                        "app_window_multi_session reconnect=%zu state=0 "
                        "exit=1\n",
                        index + 1);
                    reconnect_ok = false;
                    break;
                }
                if (!window.ActivateSessionTabForTesting(id)) {
                    reconnect_ok = false;
                    break;
                }
                const std::wstring marker = ReconnectMarker(index);
                SendText(window.hwnd(), ReconnectMarkerCommand(index));
                if (!WaitFor(
                        window.hwnd(),
                        [&window, &marker] {
                            return SnapshotContains(window, marker);
                        },
                        kSwitchTimeoutMs)) {
                    PrintStatus(window);
                    PrintSnapshot(window);
                    std::printf(
                        "app_window_multi_session reconnect=%zu marker=0 "
                        "exit=1\n",
                        index + 1);
                    reconnect_ok = false;
                    break;
                }
                ++reconnect_count;
                ++reconnect_switch_count;
            }
            if (reconnect_count == kSessionCount &&
                window.ActivateSessionTabForTesting(tab_ids[0])) {
                SendText(window.hwnd(), kCleanupCommand);
                PumpFor(window.hwnd(), 300);
            }
        }
    }
    const bool reconnect_live_ok =
        reconnect_ok && window.live_session_count_for_testing() ==
                            kSessionCount;
    const sutty::test::ProcessResourceSample resource_reconnect =
        sutty::test::SampleProcessResources();
    const auto resolver_stats =
        sutty::net::detail::ResolverExecutor::Instance()->StatsForTest();

    const bool window_close_requested =
        IsWindow(window.hwnd()) != FALSE;
    if (window_close_requested) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    }
    const bool closed = WaitFor(
        window.hwnd(),
        [&window] { return IsWindow(window.hwnd()) == FALSE; },
        20000);
    if (!closed) {
        PrintStatus(window);
        StopWindow(window.hwnd());
    }
    const sutty::test::ProcessResourceSample resource_closed =
        sutty::test::SampleProcessResources();

    const bool resource_valid =
        resource_start.memory_valid && resource_start.handles_valid &&
        resource_ready.memory_valid && resource_ready.handles_valid &&
        resource_output.memory_valid && resource_output.handles_valid &&
        resource_flood.memory_valid && resource_flood.handles_valid &&
        resource_reconnect.memory_valid && resource_reconnect.handles_valid &&
        resource_closed.memory_valid && resource_closed.handles_valid;
    const std::uint64_t peak_private =
        std::max({resource_ready.private_bytes, resource_output.private_bytes,
                  resource_flood.private_bytes,
                  resource_reconnect.private_bytes});
    const bool private_budget_ok =
        resource_valid && peak_private <= kPrivateBudgetBytes;
    const bool resource_handles_settled =
        resource_valid &&
        resource_closed.handle_count <=
            std::max(resource_output.handle_count,
                     resource_reconnect.handle_count);

    const bool idle_cpu_ok =
        idle_cpu_percent >= 0.0 && idle_cpu_percent <= kIdleCpuBudgetPercent;
    const bool pass = sessions_ready && live_count_ok && capacity_ok &&
                      idle_cpu_ok && background_ok && switch_ok && flood_ok && reconnect_live_ok &&
                      reconnect_break_count == kSessionCount &&
                      reconnect_count == kSessionCount &&
                      reconnect_switch_count == kReconnectSwitchCount &&
                      closed && resource_valid && private_budget_ok &&
                      resource_handles_settled;
    std::printf(
        "app_window_multi_session enabled=1 sessions=%zu live=%zu "
        "capacity_lower_bound=%d markers=%zu background=%d idle_cpu=%.2f switches=%zu "
        "flood=%d flood_mb=%u flood_bytes=%zu flood_done=%zu flood_ms=%llu "
        "flood_private=%llu window=%d "
        "close=%d reconnect_sessions=%zu reconnect_breaks=%zu "
        "reconnect_switches=%zu reconnect_attempt_max=%u "
        "resolver_active=%u resolver_queue=%u resolver_peak=%u "
        "resolver_rejected=%u resolver_completed=%u resolver_abandoned=%u "
        "resources sample=%d baseline_private=%llu "
        "ready_private=%llu output_private=%llu reconnect_private=%llu "
        "closed_private=%llu "
        "baseline_working=%llu ready_working=%llu output_working=%llu "
        "reconnect_working=%llu closed_working=%llu delta_private=%llu "
        "delta_working=%llu "
        "handles_start=%u handles_ready=%u handles_output=%u "
        "handles_reconnect=%u handles_closed=%u peak_private_mib=%.2f "
        "host_key_calls=%zu exit=%d\n",
        kSessionCount, live_count_at_ready,
        capacity_ok ? 1 : 0, ready_count, background_ok ? 1 : 0,
        idle_cpu_percent, switch_count, flood_ok ? 1 : 0, flood_mb, flood_bytes, flood_done,
        static_cast<unsigned long long>(flood_elapsed_ms),
        static_cast<unsigned long long>(resource_flood.private_bytes),
        window_close_requested ? 1 : 0, closed ? 1 : 0,
        reconnect_count, reconnect_break_count, reconnect_switch_count,
        reconnect_attempt_max, resolver_stats.active_workers,
        resolver_stats.queue_depth, resolver_stats.peak_queue,
        resolver_stats.rejected, resolver_stats.completed,
        resolver_stats.abandoned, resource_valid ? 1 : 0,
        static_cast<unsigned long long>(resource_start.private_bytes),
        static_cast<unsigned long long>(resource_ready.private_bytes),
        static_cast<unsigned long long>(resource_output.private_bytes),
        static_cast<unsigned long long>(resource_reconnect.private_bytes),
        static_cast<unsigned long long>(resource_closed.private_bytes),
        static_cast<unsigned long long>(resource_start.working_set_bytes),
        static_cast<unsigned long long>(resource_ready.working_set_bytes),
        static_cast<unsigned long long>(resource_output.working_set_bytes),
        static_cast<unsigned long long>(resource_reconnect.working_set_bytes),
        static_cast<unsigned long long>(resource_closed.working_set_bytes),
        static_cast<unsigned long long>(sutty::test::ResourceDelta(
            peak_private, resource_start.private_bytes)),
        static_cast<unsigned long long>(sutty::test::ResourceDelta(
            resource_reconnect.working_set_bytes,
            resource_start.working_set_bytes)),
        resource_start.handle_count, resource_ready.handle_count,
        resource_output.handle_count, resource_reconnect.handle_count,
        resource_closed.handle_count,
        static_cast<double>(peak_private) / (1024.0 * 1024.0),
        g_host_key_prompt_calls, pass ? 0 : 1);
    return pass ? 0 : 1;
}
