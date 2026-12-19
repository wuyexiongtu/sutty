// Production 32-session acceptance: 8 tabs x 4 panes = 32 real SSH sessions in
// one AppWindow. Requires SUTTY_TEST_SSH_HOST/USER/KEY (missing env is an
// explicit skip, exit 77). Measures readiness, live count, idle CPU, 10 MiB
// aggregate flood, tab/pane switching, capacity rejection and process resources.

#include "app_window.h"
#include "commands.h"
#include "connection_dialog.h"
#include "net_deadline.h"
#include "resource_sampler.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using sutty::AppWindow;
using sutty::CommandId;
using sutty::ConnectionDraft;
using sutty::ConnectionDialogOutcome;
using sutty::ConnectionDialogResult;
using sutty::SessionTab;
using sutty::SplitDirection;
using sutty::ssh::SshAuthMethod;
using sutty::session::SessionState;

namespace {

constexpr std::size_t kTabCount = 8;
constexpr std::size_t kPanesPerTab = 4;
constexpr std::size_t kSessionCount = kTabCount * kPanesPerTab;
constexpr std::uint64_t kPrivateBudgetBytes = 200ull * 1024ull * 1024ull;
constexpr unsigned kReadyTimeoutMs = 25000;
constexpr unsigned kMarkerTimeoutMs = 15000;
constexpr unsigned kFloodMarkerTimeoutMs = 20000;

std::wstring g_host;
std::wstring g_user;
std::wstring g_key;
std::uint16_t g_port = 22;
unsigned g_host_key_prompts = 0;

std::wstring Environment(const wchar_t* name) {
    const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
    if (length == 0) {
        return std::wstring();
    }
    std::wstring value(length, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), length);
    if (written == 0 || written >= length) {
        return std::wstring();
    }
    value.resize(written);
    return value;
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

bool ConfigureFromEnvironment() {
    g_host = Environment(L"SUTTY_TEST_SSH_HOST");
    g_user = Environment(L"SUTTY_TEST_SSH_USER");
    g_key = Environment(L"SUTTY_TEST_SSH_KEY");
    if (g_host.empty() || g_user.empty() || g_key.empty()) {
        return false;
    }
    const std::wstring port_text = Environment(L"SUTTY_TEST_SSH_PORT");
    if (!port_text.empty()) {
        const unsigned long parsed = std::wcstoul(port_text.c_str(), nullptr, 10);
        if (parsed == 0 || parsed > 65535) {
            return false;
        }
        g_port = static_cast<std::uint16_t>(parsed);
    }
    return true;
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

bool AcceptHostKeyPrompt(HWND, const sutty::ssh::HostKeyInfo&) {
    ++g_host_key_prompts;
    return true;
}

ConnectionDialogResult AcceptedDialog(HWND, ConnectionDraft* draft) {
    if (draft != nullptr) {
        draft->host = g_host;
        draft->port = g_port;
        draft->user = g_user;
        draft->auth_method = SshAuthMethod::kPublicKey;
        draft->private_key_path = g_key;
    }
    return ConnectionDialogResult{ConnectionDialogOutcome::kAccepted, {}};
}

bool PaneReady(const AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    return pane != nullptr && pane->worker != nullptr &&
           pane->last_state == SessionState::kRunning &&
           pane->has_received_screen_snapshot &&
           pane->grid_columns > 0 && pane->grid_rows > 0;
}

bool SnapshotContains(const AppWindow& window, std::uint32_t pane_id,
                      std::wstring_view needle) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    if (pane == nullptr) {
        return false;
    }
    const auto& snapshot = pane->text_snapshot;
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

bool ClickPane(AppWindow* window, std::uint32_t tab_id,
               std::uint32_t pane_id) {
    const RECT rect = window->pane_rect_for_testing(tab_id, pane_id);
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    const int x = (rect.left + rect.right) / 2;
    const int y = (rect.top + rect.bottom) / 2;
    SendMessageW(window->hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                 MAKELPARAM(x, y));
    SendMessageW(window->hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    PumpOnce();
    return window->active_focused_pane_id_for_testing() == pane_id;
}

bool FocusPane(AppWindow* window, std::uint32_t tab_id,
               std::uint32_t pane_id) {
    return window->ActivateSessionTabForTesting(tab_id) &&
           ClickPane(window, tab_id, pane_id);
}

std::wstring PaneMarker(std::size_t index) {
    return L"P32_T" + std::to_wstring(index / kPanesPerTab) + L"P" +
           std::to_wstring(index % kPanesPerTab) + L"_READY";
}

std::wstring FloodMarker(std::size_t index) {
    return L"P32_FL_DONE_" + std::to_wstring(index);
}

std::string MarkerCommand(std::size_t index) {
    return "printf 'P32_T" + std::to_string(index / kPanesPerTab) + "P" +
           std::to_string(index % kPanesPerTab) + "_READY\\n'\r";
}

std::string FloodCommand(std::size_t index, std::size_t bytes) {
    return "yes P32_FLOOD | head -c " + std::to_string(bytes) +
           "; printf 'P32_FL_DONE_" + std::to_string(index) + "\\n'\r";
}

struct PaneRef {
    std::uint32_t tab_id = 0;
    std::uint32_t pane_id = 0;
    std::size_t index = 0;
};

bool WaitPaneReady(AppWindow* window, std::uint32_t pane_id,
                   const char* stage, std::size_t index) {
    if (!WaitFor(window->hwnd(),
                 [&]() { return PaneReady(*window, pane_id); },
                 kReadyTimeoutMs)) {
        const SessionTab* pane = window->session_pane_for_testing(pane_id);
        std::wstring detail;
        if (pane != nullptr && pane->worker != nullptr) {
            detail = pane->worker->status().error.detail;
        }
        std::printf(
            "FAIL p32_probe stage=%s pane=%zu ready=0 pane_exists=%d "
            "worker=%d state=%d snapshot=%d detail=%s\n",
            stage, index, pane != nullptr ? 1 : 0,
            pane != nullptr && pane->worker != nullptr ? 1 : 0,
            pane != nullptr ? static_cast<int>(pane->last_state) : -1,
            pane != nullptr ? (pane->has_received_screen_snapshot ? 1 : 0) : -1,
            Narrow(detail).c_str());
        return false;
    }
    return true;
}

bool VerifyPaneMarker(AppWindow* window, std::size_t index,
                      const std::string& command,
                      const std::wstring& marker, const char* stage) {
    const PaneRef ref{window->active_tab_id_for_testing(),
                      window->active_focused_pane_id_for_testing(), index};
    PumpFor(window->hwnd(), 300);
    if (!ClickPane(window, ref.tab_id, ref.pane_id)) {
        std::printf("FAIL p32_probe stage=%s pane=%zu focus=0\n", stage,
                    index);
        return false;
    }
    SendText(window->hwnd(), command);
    if (!WaitFor(window->hwnd(),
                 [&]() {
                     return SnapshotContains(*window, ref.pane_id, marker);
                 },
                 kMarkerTimeoutMs)) {
        const SessionTab* pane = window->session_pane_for_testing(ref.pane_id);
        const auto& snapshot =
            pane != nullptr ? pane->text_snapshot : window->text_snapshot_for_testing();
        std::printf(
            "FAIL p32_probe stage=%s pane=%zu marker=0 tab=%u pane_id=%u "
            "focus=%u snapshot_rows=%zu status=%s\n",
            stage, index, ref.tab_id, ref.pane_id,
            window->focused_pane_id_for_tab_for_testing(ref.tab_id),
            snapshot.rows.size(),
            Narrow(window->status_text_for_testing()).c_str());
        for (std::size_t r = 0; r < snapshot.rows.size(); ++r) {
            std::wstring line;
            for (const auto& cell : snapshot.rows[r].cells) {
                line += cell.cluster;
            }
            std::printf("SNAP row=%zu text=[%s]\n", r,
                        Narrow(line).c_str());
        }
        return false;
    }
    return true;
}

bool SplitForProbe(AppWindow* window, std::uint32_t tab_id,
                   std::size_t expected_count, CommandId command,
                   std::uint32_t* focus, std::size_t index) {
    SendMessageW(window->hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(command), 0);
    PumpOnce();
    const std::uint32_t new_focus =
        window->active_focused_pane_id_for_testing();
    if (new_focus == 0 ||
        window->pane_count_for_tab_for_testing(tab_id) != expected_count) {
        std::printf(
            "FAIL p32_probe split pane=%zu tab=%u count=%zu expected=%zu "
            "focus=%u status=%s\n",
            index, tab_id, window->pane_count_for_tab_for_testing(tab_id),
            expected_count, new_focus,
            Narrow(window->status_text_for_testing()).c_str());
        return false;
    }
    if (!WaitPaneReady(window, new_focus, "split", index)) {
        return false;
    }
    *focus = new_focus;
    return true;
}

}  // namespace

int main() {
    SetProcessDPIAware();
    if (!ConfigureFromEnvironment()) {
        std::printf("p32_probe skip=1 reason=missing_env exit=77\n");
        return 77;
    }

    const sutty::test::ProcessResourceSample resource_start =
        sutty::test::SampleProcessResources();
    AppWindow window(
        GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96}, false);
    if (!window.Create(SW_SHOW)) {
        std::printf("FAIL p32_probe window=0 exit=1\n");
        return 1;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    window.SetConnectionDialogFactoryForTesting(&AcceptedDialog);

    std::vector<PaneRef> panes;
    panes.reserve(kSessionCount);
    bool ready_ok = true;
    std::size_t ready_count = 0;
    std::uint32_t previous_tab_id = 0;
    for (std::size_t t = 0; t < kTabCount && ready_ok; ++t) {
        SendMessageW(window.hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(CommandId::kFileNewSession), 0);
        PumpOnce();
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        const std::uint32_t primary =
            window.active_focused_pane_id_for_testing();
        if (window.session_tab_count_for_testing() != t + 1 || tab_id == 0 ||
            tab_id == previous_tab_id || primary == 0) {
            std::printf(
                "FAIL p32_probe new_tab t=%zu tabs=%u tab=%u prev=%u "
                "primary=%u status=%s\n",
                t, window.session_tab_count_for_testing(), tab_id,
                previous_tab_id, primary,
                Narrow(window.status_text_for_testing()).c_str());
            ready_ok = false;
            break;
        }
        previous_tab_id = tab_id;
        if (!WaitPaneReady(&window, primary, "primary",
                           t * kPanesPerTab)) {
            ready_ok = false;
            break;
        }
        const std::size_t base = t * kPanesPerTab;
        if (!VerifyPaneMarker(&window, base, MarkerCommand(base),
                              PaneMarker(base), "primary")) {
            ready_ok = false;
            break;
        }
        panes.push_back(PaneRef{tab_id, primary, base});
        ++ready_count;

        std::uint32_t p2 = 0;
        if (!SplitForProbe(&window, tab_id, 2,
                           CommandId::kSessionSplitRight, &p2, base + 1) ||
            !VerifyPaneMarker(&window, base + 1, MarkerCommand(base + 1),
                              PaneMarker(base + 1), "split_right") ||
            p2 == primary) {
            ready_ok = false;
            break;
        }
        panes.push_back(PaneRef{tab_id, p2, base + 1});
        ++ready_count;

        std::uint32_t p3 = 0;
        if (!SplitForProbe(&window, tab_id, 3,
                           CommandId::kSessionSplitDown, &p3, base + 2) ||
            !VerifyPaneMarker(&window, base + 2, MarkerCommand(base + 2),
                              PaneMarker(base + 2), "split_down_right") ||
            p3 == primary || p3 == p2) {
            ready_ok = false;
            break;
        }
        panes.push_back(PaneRef{tab_id, p3, base + 2});
        ++ready_count;

        if (!ClickPane(&window, tab_id, primary)) {
            std::printf("FAIL p32_probe focus_primary t=%zu\n", t);
            ready_ok = false;
            break;
        }
        std::uint32_t p4 = 0;
        if (!SplitForProbe(&window, tab_id, 4,
                           CommandId::kSessionSplitDown, &p4, base + 3) ||
            !VerifyPaneMarker(&window, base + 3, MarkerCommand(base + 3),
                              PaneMarker(base + 3), "split_down_primary") ||
            p4 == primary || p4 == p2 || p4 == p3) {
            ready_ok = false;
            break;
        }
        panes.push_back(PaneRef{tab_id, p4, base + 3});
        ++ready_count;
    }

    const std::size_t live_count = window.live_session_count_for_testing();
    const bool live_ok = ready_ok && live_count == kSessionCount &&
                         panes.size() == kSessionCount;
    const sutty::test::ProcessResourceSample resource_ready =
        sutty::test::SampleProcessResources();

    double idle_cpu_percent = -1.0;
    if (live_ok) {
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

    bool capacity_ok = false;
    if (live_ok) {
        sutty::session::SessionError extra_error;
        sutty::ssh::SshSessionConfig extra_config;
        const bool extra_started =
            window.StartSession(std::move(extra_config), &extra_error);
        capacity_ok = !extra_started &&
                      extra_error.code ==
                          sutty::session::SessionErrorCode::kCapacity &&
                      window.live_session_count_for_testing() ==
                          kSessionCount;
    }

    bool flood_ok = false;
    std::size_t flood_done = 0;
    std::uint64_t flood_elapsed_ms = 0;
    std::size_t flood_bytes = 0;
    std::size_t flood_switches = 0;
    if (live_ok) {
        constexpr std::size_t kFloodMiB = 10;
        flood_bytes = kFloodMiB * 1024u * 1024u;
        const std::size_t per_pane = flood_bytes / kSessionCount;
        bool send_ok = true;
        const ULONGLONG flood_start = GetTickCount64();
        for (const PaneRef& ref : panes) {
            if (!FocusPane(&window, ref.tab_id, ref.pane_id)) {
                std::printf(
                    "FAIL p32_probe flood_focus pane=%zu tab=%u pane=%u\n",
                    ref.index, ref.tab_id, ref.pane_id);
                send_ok = false;
                break;
            }
            ++flood_switches;
            SendText(window.hwnd(), FloodCommand(ref.index, per_pane));
        }
        if (send_ok) {
            for (const PaneRef& ref : panes) {
                if (!FocusPane(&window, ref.tab_id, ref.pane_id)) {
                    std::printf(
                        "FAIL p32_probe flood_verify_focus pane=%zu\n",
                        ref.index);
                    send_ok = false;
                    break;
                }
                ++flood_switches;
                if (!WaitFor(
                        window.hwnd(),
                        [&]() {
                            return SnapshotContains(window, ref.pane_id,
                                                    FloodMarker(ref.index));
                        },
                        kFloodMarkerTimeoutMs)) {
                    std::printf(
                        "FAIL p32_probe flood_marker pane=%zu tab=%u "
                        "pane_id=%u status=%s\n",
                        ref.index, ref.tab_id, ref.pane_id,
                        Narrow(window.status_text_for_testing()).c_str());
                    send_ok = false;
                    break;
                }
                ++flood_done;
            }
        }
        flood_elapsed_ms = GetTickCount64() - flood_start;
        flood_ok = send_ok && flood_done == kSessionCount;
    }

    PumpFor(window.hwnd(), 100);
    const sutty::test::ProcessResourceSample resource_flood =
        sutty::test::SampleProcessResources();
    const auto resolver_stats =
        sutty::net::detail::ResolverExecutor::Instance()->StatsForTest();

    bool window_closed = false;
    const bool window_close_requested = IsWindow(window.hwnd()) != FALSE;
    if (window_close_requested) {
        SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    }
    window_closed = WaitFor(
        window.hwnd(), [&]() { return IsWindow(window.hwnd()) == FALSE; },
        30000);
    if (!window_closed && IsWindow(window.hwnd()) != FALSE) {
        DestroyWindow(window.hwnd());
        PumpOnce();
    }
    const sutty::test::ProcessResourceSample resource_closed =
        sutty::test::SampleProcessResources();

    const bool resource_valid =
        resource_start.memory_valid && resource_start.handles_valid &&
        resource_ready.memory_valid && resource_ready.handles_valid &&
        resource_flood.memory_valid && resource_flood.handles_valid &&
        resource_closed.memory_valid && resource_closed.handles_valid;
    const std::uint64_t peak_private =
        std::max({resource_ready.private_bytes, resource_flood.private_bytes});
    const std::uint64_t peak_working =
        std::max({resource_ready.working_set_bytes,
                  resource_flood.working_set_bytes});
    const bool private_budget_ok =
        resource_valid && peak_private <= kPrivateBudgetBytes;
    const bool pass = ready_ok && live_ok && capacity_ok && flood_ok &&
                      window_closed;
    std::printf(
        "p32_probe tabs=%zu panes=%zu ready=%zu live=%zu capacity33=%d "
        "idle_cpu=%.2f flood=%d flood_bytes=%zu flood_done=%zu "
        "flood_switches=%zu flood_ms=%llu resolver_active=%u "
        "resolver_queue=%u resolver_peak=%u resolver_rejected=%u "
        "resolver_completed=%u resolver_abandoned=%u resources=%d "
        "baseline_private=%llu ready_private=%llu flood_private=%llu "
        "closed_private=%llu peak_private=%llu peak_private_mib=%.2f "
        "budget200=%d baseline_working=%llu ready_working=%llu "
        "flood_working=%llu closed_working=%llu peak_working=%llu "
        "handles_start=%u handles_ready=%u handles_flood=%u "
        "handles_closed=%u host_key_calls=%u window=%d close=%d exit=%d\n",
        kTabCount, kPanesPerTab, ready_count, live_count,
        capacity_ok ? 1 : 0, idle_cpu_percent, flood_ok ? 1 : 0, flood_bytes,
        flood_done, flood_switches,
        static_cast<unsigned long long>(flood_elapsed_ms),
        resolver_stats.active_workers, resolver_stats.queue_depth,
        resolver_stats.peak_queue, resolver_stats.rejected,
        resolver_stats.completed, resolver_stats.abandoned,
        resource_valid ? 1 : 0,
        static_cast<unsigned long long>(resource_start.private_bytes),
        static_cast<unsigned long long>(resource_ready.private_bytes),
        static_cast<unsigned long long>(resource_flood.private_bytes),
        static_cast<unsigned long long>(resource_closed.private_bytes),
        static_cast<unsigned long long>(peak_private),
        static_cast<double>(peak_private) / (1024.0 * 1024.0),
        private_budget_ok ? 1 : 0,
        static_cast<unsigned long long>(resource_start.working_set_bytes),
        static_cast<unsigned long long>(resource_ready.working_set_bytes),
        static_cast<unsigned long long>(resource_flood.working_set_bytes),
        static_cast<unsigned long long>(resource_closed.working_set_bytes),
        static_cast<unsigned long long>(peak_working),
        resource_start.handle_count, resource_ready.handle_count,
        resource_flood.handle_count, resource_closed.handle_count,
        g_host_key_prompts, window_close_requested ? 1 : 0,
        window_closed ? 1 : 0, pass ? 0 : 1);
    return pass ? 0 : 1;
}