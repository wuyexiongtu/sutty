// P4-08 real Ubuntu SSH acceptance for the command-history popup.
// Required environment: SUTTY_TEST_SSH_HOST, SUTTY_TEST_SSH_PORT,
// SUTTY_TEST_SSH_USER, SUTTY_TEST_SSH_KEY. Optional:
// SUTTY_TEST_EXPECT_SHELL=bash|zsh|fish (default bash), with matching seeded
// "*history*" entries in the remote shell history. Returns 77 when skipped.

#include "app_window.h"
#include "commands.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using sutty::AppWindow;
using sutty::CommandId;
using sutty::ConnectionDialogOutcome;
using sutty::ConnectionDialogResult;
using sutty::ConnectionDraft;
using sutty::SessionTab;
using sutty::ssh::SshAuthMethod;
using sutty::session::SessionState;

namespace {

std::wstring g_host;
std::wstring g_user;
std::wstring g_key;
std::wstring g_shell = L"bash";
std::uint16_t g_port = 22;
unsigned g_host_key_prompts = 0;

std::wstring Environment(const wchar_t* name) {
    const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
    if (length == 0) {
        return std::wstring();
    }
    std::wstring value(length, L'\0');
    const DWORD written =
        GetEnvironmentVariableW(name, value.data(), length);
    value.resize(written);
    return value;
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
    const std::wstring shell = Environment(L"SUTTY_TEST_EXPECT_SHELL");
    if (!shell.empty()) {
        g_shell = shell;
    }
    return g_shell == L"bash" || g_shell == L"zsh" || g_shell == L"fish";
}

bool PaneReady(const AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    return pane != nullptr && pane->worker != nullptr &&
           pane->last_state == SessionState::kRunning &&
           pane->has_received_screen_snapshot && pane->grid_columns > 0 &&
           pane->grid_rows > 0;
}

void SendChar(HWND hwnd, wchar_t ch) {
    SendMessageW(hwnd, WM_CHAR, static_cast<WPARAM>(ch), 0);
}

void SendText(HWND hwnd, const wchar_t* text) {
    for (const wchar_t* p = text; p != nullptr && *p != L'\0'; ++p) {
        SendChar(hwnd, *p);
    }
}

bool Contains(const std::vector<std::wstring>& values,
              const std::wstring& target) {
    for (const std::wstring& value : values) {
        if (value == target) {
            return true;
        }
    }
    return false;
}

std::wstring ScreenText(const SessionTab* pane) {
    std::wstring text;
    if (pane == nullptr || pane->last_frame == nullptr) {
        return text;
    }
    for (const auto& line : pane->last_frame->screen.lines) {
        for (const auto& cell : line.cells) {
            text += cell.cluster;
        }
        text.push_back(L'\n');
    }
    return text;
}

std::size_t CountOccurrences(const std::wstring& text,
                             const std::wstring& pattern) {
    if (pattern.empty()) {
        return 0;
    }
    std::size_t count = 0;
    std::size_t offset = 0;
    while ((offset = text.find(pattern, offset)) != std::wstring::npos) {
        ++count;
        offset += pattern.size();
    }
    return count;
}

bool RunAcceptance() {
    const std::wstring expected_beta =
        L"echo " + g_shell + L"-history-beta";
    const std::wstring expected_alpha =
        L"echo " + g_shell + L"-history-alpha";
    const std::wstring marker = g_shell + L"-history-beta";

    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false);
    if (!window.Create(SW_SHOW)) {
        puts("FAIL window create");
        return false;
    }
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    window.SetConnectionDialogFactoryForTesting(&AcceptedDialog);

    bool ok = false;
    do {
        SendMessageW(window.hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(CommandId::kFileNewSession), 0);
        PumpOnce();
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        const std::uint32_t pane_id = window.active_focused_pane_id_for_testing();
        if (window.session_tab_count_for_testing() != 1 || tab_id == 0 ||
            pane_id == 0 ||
            !WaitFor(window.hwnd(),
                     [&]() {
                         const SessionTab* pane =
                             window.session_pane_for_testing(pane_id);
                         return PaneReady(window, pane_id) ||
                                (pane != nullptr &&
                                 pane->last_state == SessionState::kFailed);
                     },
                     20000)) {
            const SessionTab* pane = window.session_pane_for_testing(pane_id);
            std::wstring detail;
            int error_code = -1;
            if (pane != nullptr && pane->worker != nullptr) {
                const sutty::session::SessionStatus st = pane->worker->status();
                detail = st.error.detail;
                error_code = static_cast<int>(st.error.code);
            }
            std::printf(
                "FAIL primary ready tabs=%u tab=%u pane=%u worker=%d state=%d "
                "snapshot=%d host_key=%u code=%d detail=%ls status=%ls\n",
                window.session_tab_count_for_testing(), tab_id, pane_id,
                pane != nullptr && pane->worker != nullptr ? 1 : 0,
                pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                pane != nullptr ? (pane->has_received_screen_snapshot ? 1 : 0)
                                : -1,
                g_host_key_prompts, error_code, detail.c_str(),
                window.status_text_for_testing().c_str());
            break;
        }

        const SessionTab* pane = window.session_pane_for_testing(pane_id);
        if (!WaitFor(window.hwnd(),
                     [&]() {
                         pane = window.session_pane_for_testing(pane_id);
                         return (pane != nullptr &&
                                 pane->command_history.remote_entry_count() > 0) ||
                                (pane != nullptr &&
                                 pane->last_state == SessionState::kFailed);
                     },
                     15000)) {
            const std::size_t remote_entries =
                pane != nullptr ? pane->command_history.remote_entry_count() : 0;
            int error_code = -1;
            int state = -1;
            std::wstring detail;
            if (pane != nullptr && pane->worker != nullptr) {
                const sutty::session::SessionStatus st = pane->worker->status();
                error_code = static_cast<int>(st.error.code);
                state = static_cast<int>(st.state);
                detail = st.error.detail;
            }
            std::printf(
                "FAIL remote history load entries=%zu state=%d code=%d detail=%ls "
                "host_key=%u status=%ls\n",
                remote_entries, state, error_code, detail.c_str(),
                g_host_key_prompts, window.status_text_for_testing().c_str());
            break;
        }
        const std::size_t remote_entries =
            pane->command_history.remote_entry_count();
        int pre_state = -1;
        int pre_code = -1;
        std::wstring pre_detail;
        if (pane != nullptr && pane->worker != nullptr) {
            const sutty::session::SessionStatus st = pane->worker->status();
            pre_state = static_cast<int>(st.state);
            pre_code = static_cast<int>(st.error.code);
            pre_detail = st.error.detail;
        }
        if (pane == nullptr || pane->last_state != SessionState::kRunning ||
            pre_state != static_cast<int>(SessionState::kRunning) ||
            remote_entries == 0) {
            std::printf(
                "FAIL session not running after history load entries=%zu "
                "last_state=%d state=%d code=%d detail=%ls status=%ls\n",
                remote_entries,
                pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                pre_state, pre_code, pre_detail.c_str(),
                window.status_text_for_testing().c_str());
            break;
        }

        SendText(window.hwnd(), L"-history-");
        PumpOnce();
        if (!window.history_popup_visible_for_testing() ||
            !Contains(window.history_popup_matches_for_testing(),
                      expected_beta) ||
            !Contains(window.history_popup_matches_for_testing(),
                      expected_alpha)) {
            const std::vector<std::wstring> matches =
                window.history_popup_matches_for_testing();
            const SessionTab* fresh_pane =
                window.session_pane_for_testing(pane_id);
            const bool typed_echoed =
                ScreenText(fresh_pane).find(L"-history-") != std::wstring::npos;
            std::printf(
                "FAIL popup visible=%d matches=%zu expect=%ls/%ls "
                "line=%ls line_len=%zu input_enabled=%d read_only=%d alt=%d "
                "pending=%zu input_failed=%d state=%d ime_active=%d "
                "ime_pending=%d search=%d focus_pane=%u pane=%u echo=%d\n",
                window.history_popup_visible_for_testing() ? 1 : 0,
                matches.size(), expected_beta.c_str(), expected_alpha.c_str(),
                pane != nullptr ? pane->command_history.current_line().c_str()
                                : L"<null>",
                pane != nullptr ? pane->command_history.current_line().size() : 0,
                pane != nullptr ? (pane->input_enabled ? 1 : 0) : -1,
                pane != nullptr ? (pane->read_only ? 1 : 0) : -1,
                pane != nullptr ? (pane->alt_screen ? 1 : 0) : -1,
                pane != nullptr ? pane->pending_input.size() : 0,
                pane != nullptr ? (pane->input_failed ? 1 : 0) : -1,
                pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                window.ime_active_for_testing() ? 1 : 0,
                window.ime_result_pending_for_testing() ? 1 : 0,
                window.search_visible_for_testing() ? 1 : 0,
                window.active_focused_pane_id_for_testing(), pane_id,
                typed_echoed ? 1 : 0);
            break;
        }
        if (!window.history_popup_matches_for_testing().empty() &&
            window.history_popup_matches_for_testing()[0] != expected_beta) {
            std::printf("FAIL newest first actual=%ls expected=%ls\n",
                        window.history_popup_matches_for_testing()[0].c_str(),
                        expected_beta.c_str());
            break;
        }

        const RECT popup = window.history_popup_rect_for_testing();
        const RECT pane_rect = window.pane_rect_for_testing(tab_id, pane_id);
        if (popup.right <= popup.left || popup.bottom <= popup.top ||
            popup.left < pane_rect.left || popup.top < pane_rect.top ||
            popup.right > pane_rect.right || popup.bottom > pane_rect.bottom) {
            puts("FAIL popup geometry");
            break;
        }

        // RC-06-2: Right accepts the selected candidate; Tab is forwarded to
        // the remote shell for native completion.
        SendMessageW(window.hwnd(), WM_KEYDOWN, VK_RIGHT, 0);
        PumpOnce();
        if (!WaitFor(window.hwnd(),
                     [&]() {
                         return !window.history_popup_visible_for_testing();
                     },
                     3000)) {
            puts("FAIL right did not hide popup");
            break;
        }
        if (!WaitFor(window.hwnd(),
                     [&]() {
                         return CountOccurrences(ScreenText(
                                     window.session_pane_for_testing(pane_id)),
                                 marker) > 0;
                     },
                     5000)) {
            puts("FAIL right fill not visible on terminal");
            break;
        }
        const std::size_t before_enter = CountOccurrences(
            ScreenText(window.session_pane_for_testing(pane_id)), marker);

        SendChar(window.hwnd(), L'\r');
        PumpOnce();
        if (!WaitFor(window.hwnd(),
                     [&]() {
                         return CountOccurrences(ScreenText(
                                     window.session_pane_for_testing(pane_id)),
                                 marker) > before_enter;
                     },
                     10000)) {
            std::printf("FAIL enter did not execute before=%llu after=%llu\n",
                        static_cast<unsigned long long>(before_enter),
                        static_cast<unsigned long long>(CountOccurrences(
                            ScreenText(window.session_pane_for_testing(pane_id)),
                            marker)));
            break;
        }
        pane = window.session_pane_for_testing(pane_id);
        bool local_recorded = false;
        for (const std::wstring& entry : pane->command_history.entries()) {
            if (entry == expected_beta) {
                local_recorded = true;
                break;
            }
        }
        if (!local_recorded) {
            puts("FAIL enter not recorded in local history");
            break;
        }

        std::printf(
            "history_real_acceptance shell=%ls remote_entries=%zu popup=1 "
            "right=1 enter=1 host_key=%u exit=0\n",
            g_shell.c_str(), remote_entries, g_host_key_prompts);
        ok = true;
    } while (false);

    if (IsWindow(window.hwnd()) != FALSE) {
        DestroyWindow(window.hwnd());
    }
    return ok;
}

}  // namespace

int main() {
    if (!ConfigureFromEnvironment()) {
        std::printf("history_real_acceptance skip=1 exit=77\n");
        return 77;
    }
    SetProcessDPIAware();
    return RunAcceptance() ? 0 : 1;
}