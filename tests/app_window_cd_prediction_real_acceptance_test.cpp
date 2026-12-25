// RC-02-4 real Ubuntu SSH acceptance for cd directory prediction.
// Required environment: SUTTY_TEST_SSH_HOST, SUTTY_TEST_SSH_PORT,
// SUTTY_TEST_SSH_USER, SUTTY_TEST_SSH_KEY. Optional:
// SUTTY_TEST_EXPECT_SHELL=bash|zsh|fish (default bash). Fixture root defaults
// to /home/jm/sutty-rc02-fixture and home marker to /home/jm/sutty-rc02-home
// (override with SUTTY_TEST_CD_FIXTURE_ROOT / SUTTY_TEST_CD_HOME_MARKER).
// Returns 77 when skipped.

#include "app_window.h"
#include "commands.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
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
std::wstring g_fixture_root = L"/home/jm/sutty-rc02-fixture";
std::wstring g_home_marker = L"/home/jm/sutty-rc02-home";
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

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    if (needed <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(),
                        static_cast<int>(text.size()), result.data(), needed,
                        nullptr, nullptr);
    return result;
}

std::wstring Utf8ToWide(const std::string& bytes) {
    if (bytes.empty()) {
        return std::wstring();
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
        static_cast<int>(bytes.size()), nullptr, 0);
    if (needed <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                        static_cast<int>(bytes.size()), result.data(),
                        needed);
    return result;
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
    while (GetTickCount64() < deadline) {
        if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
            return;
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
        const unsigned long parsed =
            std::wcstoul(port_text.c_str(), nullptr, 10);
        if (parsed == 0 || parsed > 65535) {
            return false;
        }
        g_port = static_cast<std::uint16_t>(parsed);
    }
    const std::wstring shell = Environment(L"SUTTY_TEST_EXPECT_SHELL");
    if (!shell.empty()) {
        g_shell = shell;
    }
    const std::wstring fixture_root =
        Environment(L"SUTTY_TEST_CD_FIXTURE_ROOT");
    if (!fixture_root.empty()) {
        g_fixture_root = fixture_root;
    }
    const std::wstring home_marker =
        Environment(L"SUTTY_TEST_CD_HOME_MARKER");
    if (!home_marker.empty()) {
        g_home_marker = home_marker;
    }
    return g_shell == L"bash" || g_shell == L"zsh" ||
           g_shell == L"fish";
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

void SendKey(HWND hwnd, UINT vk) {
    const LPARAM scan =
        static_cast<LPARAM>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    const LPARAM lparam = 1 | (scan << 16);
    SendMessageW(hwnd, WM_KEYDOWN, static_cast<WPARAM>(vk), lparam);
    PumpOnce();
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

std::wstring CurrentDirectory(const AppWindow& window,
                              std::uint32_t pane_id) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    if (pane == nullptr || pane->worker == nullptr) {
        return std::wstring();
    }
    const sutty::session::SessionStatus status = pane->worker->status();
    return Utf8ToWide(status.current_directory);
}

std::wstring CurrentLine(const AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    if (pane == nullptr) {
        return std::wstring();
    }
    return pane->command_history.current_line();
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

std::wstring LastScreenTail(const AppWindow& window, std::uint32_t pane_id) {
    std::wstring text = ScreenText(window.session_pane_for_testing(pane_id));
    if (text.size() > 600) {
        return text.substr(text.size() - 600);
    }
    return text;
}

bool WaitRunning(AppWindow& window, std::uint32_t pane_id,
                 const std::wstring& expected_cwd, const char* label) {
    const bool ok = WaitFor(
        window.hwnd(),
        [&]() {
            return PaneReady(window, pane_id) &&
                   CurrentDirectory(window, pane_id) == expected_cwd &&
                   CurrentLine(window, pane_id).empty();
        },
        10000);
    if (!ok) {
        std::printf(
            "FAIL %s cwd=%ls expected=%ls line=%ls state=%d tail=%ls\n",
            label, CurrentDirectory(window, pane_id).c_str(),
            expected_cwd.c_str(), CurrentLine(window, pane_id).c_str(),
            window.session_pane_for_testing(pane_id) != nullptr
                ? static_cast<int>(
                      window.session_pane_for_testing(pane_id)->last_state)
                : -1,
            LastScreenTail(window, pane_id).c_str());
    }
    return ok;
}

bool ResetToRoot(AppWindow& window, std::uint32_t pane_id) {
    std::wstring command = L"cd ";
    command += g_fixture_root;
    SendText(window.hwnd(), command.c_str());
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id, g_fixture_root, "reset.cwd");
}

bool WaitDirectorySuggestion(AppWindow& window, std::uint32_t pane_id,
                             const std::wstring& display, const char* label) {
    const bool ok = WaitFor(
        window.hwnd(),
        [&]() {
            if (!window.history_popup_visible_for_testing()) {
                return false;
            }
            const std::wstring header =
                window.history_popup_header_for_testing();
            if (header.rfind(L"命令建议 (", 0) != 0) {
                return false;
            }
            return Contains(window.history_popup_matches_for_testing(),
                            display);
        },
        5000);
    if (ok) {
        // Local/session or remote history may race with the directory result;
        // walk to index 0 (clamped) so the first directory item is selected
        // even if late-result identity preservation left the cursor on a
        // history row.
        for (int i = 0;
             i < 128 &&
             window.history_popup_selected_for_testing() > 0;
             ++i) {
            SendKey(window.hwnd(), VK_UP);
        }
    }
    if (!ok || window.history_popup_selected_for_testing() != 0) {
        const std::vector<std::wstring> matches =
            window.history_popup_matches_for_testing();
        std::printf(
            "FAIL %s popup=%d header=[%s] matches=%zu first=[%s] "
            "selected=%zu line=[%s] cwd=[%s]\n",
            label, window.history_popup_visible_for_testing() ? 1 : 0,
            WideToUtf8(window.history_popup_header_for_testing()).c_str(),
            matches.size(),
            WideToUtf8(matches.empty() ? L"<none>" : matches[0]).c_str(),
            window.history_popup_selected_for_testing(),
            WideToUtf8(CurrentLine(window, pane_id)).c_str(),
            WideToUtf8(CurrentDirectory(window, pane_id)).c_str());
    }
    return ok;
}

bool TabAndExpect(AppWindow& window, std::uint32_t pane_id,
                  const std::wstring& typed, const std::wstring& expected_line,
                  const char* label) {
    if (!typed.empty()) {
        SendText(window.hwnd(), typed.c_str());
        PumpOnce();
    }
    // RC-06-2: Right accepts the selected candidate; Tab is forwarded to the
    // remote shell for native completion.
    SendKey(window.hwnd(), VK_RIGHT);
    const bool ok = WaitFor(
        window.hwnd(),
        [&]() {
            return !window.history_popup_visible_for_testing() &&
                   CurrentLine(window, pane_id) == expected_line;
        },
        3000);
    if (!ok) {
        std::printf(
            "FAIL %s line=[%s] expected=[%s] popup=%d\n", label,
            WideToUtf8(CurrentLine(window, pane_id)).c_str(),
            WideToUtf8(expected_line).c_str(),
            window.history_popup_visible_for_testing() ? 1 : 0);
    }
    return ok;
}

bool RunDirectoryCase(AppWindow& window, std::uint32_t pane_id,
                      const wchar_t* typed, const wchar_t* display,
                      const wchar_t* expected_line,
                      const std::wstring& expected_cwd, const char* label) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    SendText(window.hwnd(), typed);
    PumpOnce();
    if (!WaitDirectorySuggestion(window, pane_id, display, label)) {
        return false;
    }
    if (!TabAndExpect(window, pane_id, L"", expected_line, label)) {
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id, expected_cwd, label);
}

bool RunBulkCapCase(AppWindow& window, std::uint32_t pane_id) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    SendText(window.hwnd(), L"cd bulkroot/bul");
    PumpOnce();
    const bool ready = WaitFor(
        window.hwnd(),
        [&]() {
            if (!window.history_popup_visible_for_testing()) {
                return false;
            }
            const std::vector<std::wstring> matches =
                window.history_popup_matches_for_testing();
            return matches.size() == 64 &&
                   matches[0] == L"cd bulkroot/bulk001";
        },
        5000);
    if (ready) {
        for (int i = 0;
             i < 128 &&
             window.history_popup_selected_for_testing() > 0;
             ++i) {
            SendKey(window.hwnd(), VK_UP);
        }
    }
    if (!ready || window.history_popup_selected_for_testing() != 0) {
        const std::vector<std::wstring> matches =
            window.history_popup_matches_for_testing();
        std::printf("FAIL bulk.cap popup=%d count=%zu first=%ls header=%ls\n",
                    window.history_popup_visible_for_testing() ? 1 : 0,
                    matches.size(),
                    matches.empty() ? L"<none>" : matches[0].c_str(),
                    window.history_popup_header_for_testing().c_str());
        return false;
    }
    if (window.history_popup_header_for_testing() !=
        L"命令建议 (64 项)  ↑↓ 选择  → 填入  Enter 提交  Esc 关闭") {
        std::printf("FAIL bulk.header header=%ls\n",
                    window.history_popup_header_for_testing().c_str());
        return false;
    }
    if (!TabAndExpect(window, pane_id, L"", L"cd bulkroot/bulk001/",
                      "bulk.tab")) {
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id,
                       g_fixture_root + L"/bulkroot/bulk001", "bulk.enter");
}

bool RunDashCase(AppWindow& window, std::uint32_t pane_id) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    SendText(window.hwnd(), L"cd ./-d");
    PumpOnce();
    if (!WaitDirectorySuggestion(window, pane_id, L"cd ./-dash", "dash.popup")) {
        return false;
    }
    if (!TabAndExpect(window, pane_id, L"", L"cd ./-dash/", "dash.tab")) {
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id, g_fixture_root + L"/-dash",
                       "dash.enter");
}

bool RunNonexistentCase(AppWindow& window, std::uint32_t pane_id) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    // Use a per-run unique nonexistent directory so history entries recorded by
// earlier acceptance runs can never turn the missing-path case into a
// legitimate history popup match.
    wchar_t missing_command[96] = {0};
    std::swprintf(missing_command, 96, L"cd __rc02_missing_%llx/",
                  static_cast<unsigned long long>(GetTickCount64()) ^
                      (static_cast<unsigned long long>(GetCurrentProcessId())
                       << 16));
    SendText(window.hwnd(), missing_command);
    PumpFor(window.hwnd(), 700);
    const bool hidden = WaitFor(
        window.hwnd(),
        [&]() { return !window.history_popup_visible_for_testing(); },
        2500);
    if (!hidden) {
        const std::vector<std::wstring> matches =
            window.history_popup_matches_for_testing();
        std::printf(
            "FAIL missing.popup header=[%s] count=%zu first=[%s] line=[%s]\n",
            WideToUtf8(window.history_popup_header_for_testing()).c_str(),
            matches.size(),
            WideToUtf8(matches.empty() ? L"<none>" : matches[0]).c_str(),
            WideToUtf8(CurrentLine(window, pane_id)).c_str());
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    PumpFor(window.hwnd(), 300);
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    if (pane == nullptr || pane->last_state != SessionState::kRunning ||
        CurrentDirectory(window, pane_id) != g_fixture_root ||
        !CurrentLine(window, pane_id).empty()) {
        std::printf(
            "FAIL missing.submit state=%d cwd=%ls line=%ls\n",
            pane != nullptr ? static_cast<int>(pane->last_state) : -1,
            CurrentDirectory(window, pane_id).c_str(),
            CurrentLine(window, pane_id).c_str());
        return false;
    }
    return true;
}

bool RunOverParentCase(AppWindow& window, std::uint32_t pane_id) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    SendText(window.hwnd(), L"cd sub");
    SendChar(window.hwnd(), L'\r');
    if (!WaitRunning(window, pane_id, g_fixture_root + L"/sub",
                     "parent.sub")) {
        return false;
    }
    SendText(window.hwnd(), L"cd ../sp");
    PumpOnce();
    if (!WaitDirectorySuggestion(window, pane_id, L"cd ../'space dir'",
                                 "parent.popup")) {
        return false;
    }
    if (!TabAndExpect(window, pane_id, L"", L"cd ../'space dir'/",
                      "parent.tab")) {
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id, g_fixture_root + L"/space dir",
                       "parent.enter");
}

bool RunHomeCase(AppWindow& window, std::uint32_t pane_id) {
    if (!ResetToRoot(window, pane_id)) {
        return false;
    }
    SendText(window.hwnd(), L"cd ~/sutty-rc02-home");
    PumpOnce();
    if (!WaitDirectorySuggestion(window, pane_id, L"cd ~/sutty-rc02-home",
                                 "home.popup")) {
        return false;
    }
    if (!TabAndExpect(window, pane_id, L"", L"cd ~/sutty-rc02-home/",
                      "home.tab")) {
        return false;
    }
    SendChar(window.hwnd(), L'\r');
    return WaitRunning(window, pane_id, g_home_marker, "home.enter");
}

bool RunAcceptance() {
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
                "FAIL primary ready tabs=%u tab=%u pane=%u state=%d "
                "snapshot=%d host_key=%u code=%d detail=%ls status=%ls\n",
                window.session_tab_count_for_testing(), tab_id, pane_id,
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
            std::printf(
                "FAIL remote history load entries=%zu state=%d host_key=%u\n",
                pane != nullptr ? pane->command_history.remote_entry_count()
                                : 0,
                pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                g_host_key_prompts);
            break;
        }
        if (!PaneReady(window, pane_id)) {
            std::printf("FAIL session not running after history load state=%d\n",
                        pane != nullptr ? static_cast<int>(pane->last_state)
                                        : -1);
            break;
        }

        // Load cwd (OSC 7) reporting in the live shell. bash/zsh use the account's
// integration scripts; the fish 3.3.1 host cannot source fish.fish (its
// top-level `return 0` is rejected), so install the equivalent prompt hook
// inline for the acceptance session.
        std::wstring integration;
        if (g_shell == L"fish") {
            integration =
                L"function __rc02_emit --on-event fish_prompt; printf "
                L"'\\033]7;file://%s%s\\007' (hostname) (string escape "
                L"--style=url -- (pwd -P)); end";
        } else {
            integration = L"source ~/.oxideterm/shell-integration/";
            integration += g_shell;
            integration += g_shell == L"bash" ? L".sh" : L".zsh";
        }
        SendText(window.hwnd(), integration.c_str());
        SendChar(window.hwnd(), L'\r');
        if (!WaitRunning(window, pane_id, L"/home/jm", "integration.cwd")) {
            break;
        }

        if (!RunDirectoryCase(window, pane_id, L"cd 中", L"cd 中文目录",
                              L"cd 中文目录/",
                              g_fixture_root + L"/中文目录", "utf8")) {
            break;
        }
        if (!RunDirectoryCase(window, pane_id, L"cd sp", L"cd 'space dir'",
                              L"cd 'space dir'/",
                              g_fixture_root + L"/space dir", "space")) {
            break;
        }
        if (!RunDirectoryCase(window, pane_id, L"cd qu", L"cd 'quo'\\''te'",
                              L"cd 'quo'\\''te'/",
                              g_fixture_root + L"/quo'te", "squote")) {
            break;
        }
        if (!RunDirectoryCase(window, pane_id, L"cd dol", L"cd 'dollar$(x)'",
                              L"cd 'dollar$(x)'/",
                              g_fixture_root + L"/dollar$(x)", "dollar")) {
            break;
        }
        if (!RunDirectoryCase(window, pane_id, L"cd sem", L"cd 'semi;colon'",
                              L"cd 'semi;colon'/",
                              g_fixture_root + L"/semi;colon", "semicolon")) {
            break;
        }
        if (!RunDashCase(window, pane_id)) {
            break;
        }
        if (!RunBulkCapCase(window, pane_id)) {
            break;
        }
        if (!RunOverParentCase(window, pane_id)) {
            break;
        }
        if (!RunHomeCase(window, pane_id)) {
            break;
        }
        if (!RunNonexistentCase(window, pane_id)) {
            break;
        }

        std::printf(
            "cd_real_acceptance shell=%ls cases=9 popup=1 right=1 enter=1 "
            "quote=1 utf8=1 bulk=1 host_key=%u exit=0\n",
            g_shell.c_str(), g_host_key_prompts);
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
        std::printf("cd_real_acceptance skip=1 exit=77\n");
        return 77;
    }
    SetProcessDPIAware();
    return RunAcceptance() ? 0 : 1;
}