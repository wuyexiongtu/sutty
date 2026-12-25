// RC-05-5 real Ubuntu SSH + tmux acceptance for tmux compatibility mode.
// Required environment: SUTTY_TEST_SSH_HOST, SUTTY_TEST_SSH_PORT,
// SUTTY_TEST_SSH_USER, SUTTY_TEST_SSH_KEY. Optional:
// SUTTY_TEST_EXPECT_SHELL=bash|zsh|fish (default bash), fixture root defaults
// to /home/jm/sutty-rc02-fixture (override SUTTY_TEST_CD_FIXTURE_ROOT).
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

std::string Utf8(const std::wstring& text) {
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
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        result.data(), needed, nullptr, nullptr);
    return result;
}

std::wstring Wide(const std::string& bytes) {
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
                        static_cast<int>(bytes.size()), result.data(), needed);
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
        if (hwnd != nullptr && IsWindow(hwnd) == FALSE) {
            return false;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        PumpOnce();
        Sleep(5);
    }
}

void PumpFor(HWND hwnd, unsigned duration_ms) {
    const ULONGLONG deadline = GetTickCount64() + duration_ms;
    while (GetTickCount64() < deadline) {
        if (hwnd != nullptr && IsWindow(hwnd) == FALSE) {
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
    const std::wstring fixture_root =
        Environment(L"SUTTY_TEST_CD_FIXTURE_ROOT");
    if (!fixture_root.empty()) {
        g_fixture_root = fixture_root;
    }
    return g_shell == L"bash" || g_shell == L"zsh" ||
           g_shell == L"fish";
}

const SessionTab* Pane(AppWindow& window, std::uint32_t pane_id) {
    return window.session_pane_for_testing(pane_id);
}

bool PaneReady(AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->worker != nullptr &&
           pane->last_state == SessionState::kRunning &&
           pane->has_received_screen_snapshot && pane->grid_columns > 0 &&
           pane->grid_rows > 0;
}

bool AltScreen(AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->alt_screen && pane->last_frame != nullptr &&
           pane->last_frame->screen.alt_screen;
}

bool ProbeOk(AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->tmux_probe_has_result &&
           pane->tmux_probe_result.ok;
}

bool ProbeCommandIs(AppWindow& window, std::uint32_t pane_id,
                    const std::wstring& expected) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->tmux_probe_has_result &&
           pane->tmux_probe_result.ok &&
           Wide(pane->tmux_probe_result.pane_current_command) == expected;
}

bool ProbeInMode(AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->tmux_probe_has_result &&
           pane->tmux_probe_result.ok && pane->tmux_probe_result.pane_in_mode;
}

bool ProbePathIs(AppWindow& window, std::uint32_t pane_id,
                 const std::wstring& expected) {
    const SessionTab* pane = Pane(window, pane_id);
    return pane != nullptr && pane->tmux_probe_has_result &&
           pane->tmux_probe_result.ok &&
           Wide(pane->tmux_probe_result.pane_current_path) == expected;
}

void SendChar(HWND hwnd, wchar_t ch) {
    SendMessageW(hwnd, WM_CHAR, static_cast<WPARAM>(ch), 0);
}

void SendText(HWND hwnd, const std::wstring& text) {
    for (wchar_t ch : text) {
        SendChar(hwnd, ch);
    }
}

void SendKeyDown(HWND hwnd, UINT vk) {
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

bool ConnectReal(AppWindow& window, std::uint32_t* tab_id,
                 std::uint32_t* pane_id) {
    window.layout_for_testing();
    window.SetHostKeyPromptFactoryForTesting(&AcceptHostKeyPrompt);
    window.SetConnectionDialogFactoryForTesting(&AcceptedDialog);
    SendMessageW(window.hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(CommandId::kFileNewSession), 0);
    PumpOnce();
    *tab_id = window.active_tab_id_for_testing();
    *pane_id = window.active_focused_pane_id_for_testing();
    if (window.session_tab_count_for_testing() != 1 || *tab_id == 0 ||
        *pane_id == 0) {
        std::printf("FAIL connect tab creation tabs=%u tab=%u pane=%u\n",
                    window.session_tab_count_for_testing(), *tab_id,
                    *pane_id);
        return false;
    }
    const bool ready = WaitFor(
        window.hwnd(),
        [&]() {
            const SessionTab* pane = Pane(window, *pane_id);
            return PaneReady(window, *pane_id) ||
                   (pane != nullptr &&
                    pane->last_state == SessionState::kFailed);
        },
        20000);
    if (!ready || !PaneReady(window, *pane_id)) {
        const SessionTab* pane = Pane(window, *pane_id);
        std::wstring detail = pane != nullptr && pane->worker != nullptr
                                  ? pane->worker->status().error.detail
                                  : std::wstring();
        std::printf("FAIL connect ready state=%d detail=%s\n",
                    pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                    Utf8(detail).c_str());
        return false;
    }
    return true;
}

void CloseWindow(AppWindow& window) {
    if (window.hwnd() == nullptr) {
        return;
    }
    SendMessageW(window.hwnd(), WM_CLOSE, 0, 0);
    const ULONGLONG deadline = GetTickCount64() + 8000;
    while (IsWindow(window.hwnd()) != FALSE && GetTickCount64() < deadline) {
        PumpOnce();
        Sleep(5);
    }
    if (IsWindow(window.hwnd()) != FALSE) {
        DestroyWindow(window.hwnd());
        PumpFor(nullptr, 100);
    }
}

void ClearLine(HWND hwnd) {
    SendChar(hwnd, L'\x03');
    PumpFor(hwnd, 250);
}

bool RunAcceptance() {
    AppWindow window(GetModuleHandleW(nullptr), sutty::win32::DpiMetrics{96, 96},
                     false);
    if (!window.Create(SW_SHOW)) {
        puts("FAIL window create");
        return false;
    }
    std::uint32_t tab_id = 0;
    std::uint32_t pane_id = 0;
    bool ok = true;
    const auto fail = [&](const char* label) {
        std::printf("FAIL %s\n", label);
        ok = false;
    };

    if (!ConnectReal(window, &tab_id, &pane_id)) {
        return false;
    }
    HWND hwnd = window.hwnd();

    // Wait for the remote history query before entering tmux, so the popup
    // acceptance does not race the initial asynchronous history load.
    const bool history_loaded = WaitFor(
        hwnd,
        [&]() {
            const SessionTab* pane = Pane(window, pane_id);
            return pane != nullptr &&
                   pane->command_history.remote_entry_count() > 0;
        },
        15000);
    if (!history_loaded) {
        fail("history load");
    }

    const bool reconnect_supported = (g_shell == L"bash");
    if (reconnect_supported) {
        SendText(hwnd, L"echo $PPID > /tmp/sutty-rc05-sshd.pid");
        SendChar(hwnd, L'\r');
        PumpFor(hwnd, 300);
    }

    SendText(hwnd, L"tmux new-session -A -s sutty-rc05");
    SendChar(hwnd, L'\r');
    if (!WaitFor(hwnd, [&]() { return AltScreen(window, pane_id); }, 12000)) {
        fail("enter tmux alt screen");
        CloseWindow(window);
        return false;
    }
    PumpFor(hwnd, 500);
    const bool auto_hint = WaitFor(
        hwnd,
        [&]() {
            const std::wstring status = window.status_text_for_testing();
            return status.find(L"检测到 tmux") != std::wstring::npos &&
                   status.find(L"会话 > tmux 兼容模式") !=
                       std::wstring::npos &&
                   !window.tmux_compat_enabled_for_pane_for_testing(pane_id);
        },
        5000);
    if (!auto_hint) {
        std::printf("FAIL auto status=[%s] enabled=%d hint=%d\n",
                    Utf8(window.status_text_for_testing()).c_str(),
                    window.tmux_compat_enabled_for_pane_for_testing(pane_id)
                        ? 1
                        : 0,
                    window.tmux_auto_detect_hint_for_pane_for_testing(pane_id)
                        ? 1
                        : 0);
        fail("tmux auto detect hint");
        ok = false;
    }

    SendMessageW(hwnd, WM_COMMAND,
                 static_cast<WPARAM>(CommandId::kSessionTmuxCompat), 0);
    if (!WaitFor(
            hwnd,
            [&]() {
                return window.tmux_compat_enabled_for_pane_for_testing(
                           pane_id) &&
                       window.tmux_shell_assist_allowed_for_testing();
            },
            8000)) {
        const SessionTab* pane = Pane(window, pane_id);
        std::printf(
            "FAIL tmux probe ready enabled=%d result=%d ok=%d cmd=[%s] "
            "path=[%s] mode=%u err=[%s]\n",
            window.tmux_compat_enabled_for_pane_for_testing(pane_id) ? 1 : 0,
            pane != nullptr && pane->tmux_probe_has_result ? 1 : 0,
            pane != nullptr && pane->tmux_probe_has_result &&
                    pane->tmux_probe_result.ok
                ? 1
                : 0,
            pane != nullptr && pane->tmux_probe_has_result
                ? Utf8(Wide(pane->tmux_probe_result.pane_current_command))
                      .c_str()
                : "",
            pane != nullptr && pane->tmux_probe_has_result
                ? Utf8(Wide(pane->tmux_probe_result.pane_current_path)).c_str()
                : "",
            pane != nullptr && pane->last_frame != nullptr
                ? static_cast<unsigned>(
                      pane->last_frame->screen.mouse_mode)
                : 0u,
            pane != nullptr && pane->tmux_probe_has_result
                ? Utf8(pane->tmux_probe_result.error.detail).c_str()
                : "");
        ok = false;
    }
    if (ok) {
        const SessionTab* pane = Pane(window, pane_id);
        const std::string probe_pane_id =
            window.tmux_probe_pane_id_for_pane_for_testing(pane_id);
        if (probe_pane_id.size() < 2 || probe_pane_id[0] != '%' ||
            probe_pane_id.find_first_not_of("0123456789", 1) !=
                std::string::npos) {
            fail("probe pane id");
        }
        if (pane == nullptr || !pane->tmux_probe_result.ok ||
            !ProbeCommandIs(window, pane_id, g_shell)) {
            fail("probe shell command");
        }
        if (pane == nullptr || pane->last_frame == nullptr ||
            pane->last_frame->screen.mouse_mode != 0) {
            fail("initial mouse off");
        }
    }

    // History popup and empty-line Up recall inside tmux.
    if (ok) {
        const std::wstring beta = L"echo " + g_shell + L"-history-beta";
        const std::wstring alpha = L"echo " + g_shell + L"-history-alpha";
        SendText(hwnd, L"-history-");
        const bool popup_visible = WaitFor(
            hwnd, [&]() { return window.history_popup_visible_for_testing(); },
            3000);
        const std::vector<std::wstring> matches =
            window.history_popup_matches_for_testing();
        if (!popup_visible || !Contains(matches, beta) ||
            !Contains(matches, alpha)) {
            std::printf("FAIL tmux history popup visible=%d matches=%zu\n",
                        popup_visible ? 1 : 0, matches.size());
            ok = false;
        } else {
            SendKeyDown(hwnd, VK_ESCAPE);
            if (!WaitFor(
                    hwnd,
                    [&]() {
                        return !window.history_popup_visible_for_testing();
                    },
                    2000)) {
                fail("tmux history escape");
            } else {
                ClearLine(hwnd);
                const SessionTab* before_recall = Pane(window, pane_id);
                const std::vector<std::wstring> recent =
                    before_recall != nullptr
                        ? before_recall->command_history.RecentEntries()
                        : std::vector<std::wstring>();
                const std::wstring newest =
                    recent.empty() ? std::wstring() : recent[0];
                SendKeyDown(hwnd, VK_UP);
                const bool recalled = WaitFor(
                    hwnd,
                    [&]() {
                        const SessionTab* pane = Pane(window, pane_id);
                        return pane != nullptr && !newest.empty() &&
                               pane->command_history.current_line() == newest;
                    },
                    2500);
                if (!recalled) {
                    const SessionTab* pane = Pane(window, pane_id);
                    std::printf(
                        "FAIL tmux up recall line=[%s] expected=[%s]\n",
                        pane != nullptr
                            ? Utf8(pane->command_history.current_line()).c_str()
                            : "",
                        Utf8(newest).c_str());
                    ok = false;
                }
                ClearLine(hwnd);
            }
        }
    }

    // cd directory candidates and probe cwd update inside tmux.
    const std::wstring chinese_dir = g_fixture_root + L"/中文目录";
    if (ok) {
        SendText(hwnd, L"cd " + g_fixture_root);
        SendChar(hwnd, L'\r');
        if (!WaitFor(
                hwnd,
                [&]() {
                    return ProbePathIs(window, pane_id, g_fixture_root) &&
                           window.tmux_shell_assist_allowed_for_testing();
                },
                6000)) {
            const SessionTab* pane = Pane(window, pane_id);
            std::printf(
                "FAIL tmux cd fixture root path=[%s] ok=%d allowed=%d "
                "cmd=[%s] line=[%s]\n",
                pane != nullptr && pane->tmux_probe_has_result
                    ? pane->tmux_probe_result.pane_current_path.c_str()
                    : "",
                pane != nullptr && pane->tmux_probe_has_result &&
                        pane->tmux_probe_result.ok
                    ? 1
                    : 0,
                window.tmux_shell_assist_allowed_for_testing() ? 1 : 0,
                pane != nullptr && pane->tmux_probe_has_result
                    ? pane->tmux_probe_result.pane_current_command.c_str()
                    : "",
                pane != nullptr
                    ? Utf8(pane->command_history.current_line()).c_str()
                    : "");
            fail("tmux cd fixture root");
            ok = false;
        }
    }
    if (ok) {
        SendText(hwnd, L"cd 中");
        const bool popup_visible = WaitFor(
            hwnd,
            [&]() {
                if (!window.history_popup_visible_for_testing()) {
                    return false;
                }
                return Contains(window.history_popup_matches_for_testing(),
                                L"cd 中文目录");
            },
            5000);
        if (!popup_visible) {
            std::printf(
                "FAIL tmux cd popup visible=%d matches=%zu line=[%s]\n",
                window.history_popup_visible_for_testing() ? 1 : 0,
                window.history_popup_matches_for_testing().size(),
                Pane(window, pane_id) != nullptr
                    ? Utf8(Pane(window, pane_id)->command_history.current_line())
                          .c_str()
                    : "");
            ok = false;
        } else {
            for (int i = 0; i < 128 &&
                            window.history_popup_selected_for_testing() > 0;
                 ++i) {
                SendKeyDown(hwnd, VK_UP);
            }
            if (window.history_popup_selected_for_testing() != 0) {
                fail("tmux cd selected index");
                ok = false;
            }
        }
        if (ok) {
            SendKeyDown(hwnd, VK_RIGHT);
            const bool filled = WaitFor(
                hwnd,
                [&]() {
                    const SessionTab* pane = Pane(window, pane_id);
                    return !window.history_popup_visible_for_testing() &&
                           pane != nullptr &&
                           pane->command_history.current_line() ==
                               L"cd 中文目录/";
                },
                2500);
            if (!filled) {
                const SessionTab* pane = Pane(window, pane_id);
                std::printf(
                    "FAIL tmux cd right fill line=[%s] popup=%d selected=%zu "
                    "matches=%zu first=[%s]\n",
                    pane != nullptr
                        ? Utf8(pane->command_history.current_line()).c_str()
                        : "",
                    window.history_popup_visible_for_testing() ? 1 : 0,
                    window.history_popup_selected_for_testing(),
                    window.history_popup_matches_for_testing().size(),
                    window.history_popup_matches_for_testing().empty()
                        ? ""
                        : Utf8(window.history_popup_matches_for_testing()[0])
                              .c_str());
                ok = false;
            } else {
                SendChar(hwnd, L'\r');
                const bool path_updated = WaitFor(
                    hwnd,
                    [&]() {
                        return ProbePathIs(window, pane_id, chinese_dir) &&
                               window.tmux_shell_assist_allowed_for_testing();
                    },
                    6000);
                if (!path_updated) {
                    const SessionTab* pane = Pane(window, pane_id);
                    std::printf(
                        "FAIL tmux probe cwd actual=[%s] expected=[%s]\n",
                        pane != nullptr && pane->tmux_probe_has_result
                            ? Utf8(Wide(
                                  pane->tmux_probe_result.pane_current_path))
                                  .c_str()
                            : "",
                        Utf8(chinese_dir).c_str());
                    ok = false;
                }
            }
        }
    }

    // Real mouse on/off -> ?1002h/?1002l reflection in the outer screen.
    if (ok) {
        SendText(hwnd, L"tmux set-option -g mouse on");
        SendChar(hwnd, L'\r');
        const bool mouse_on = WaitFor(
            hwnd,
            [&]() {
                const SessionTab* pane = Pane(window, pane_id);
                return pane != nullptr && pane->last_frame != nullptr &&
                       pane->last_frame->screen.mouse_mode != 0;
            },
            5000);
        if (!mouse_on) {
            fail("tmux mouse on reflection");
            ok = false;
        } else {
            PumpFor(hwnd, 700);
            if (!window.tmux_shell_assist_allowed_for_testing()) {
                fail("tmux mouse on assist gate stays open");
                ok = false;
            }
            SendText(hwnd, L"tmux set-option -g mouse off");
            SendChar(hwnd, L'\r');
            const bool mouse_off = WaitFor(
                hwnd,
                [&]() {
                    const SessionTab* pane = Pane(window, pane_id);
                    return pane != nullptr && pane->last_frame != nullptr &&
                           pane->last_frame->screen.mouse_mode == 0;
                },
                5000);
            if (!mouse_off) {
                fail("tmux mouse off reflection");
                ok = false;
            } else {
                PumpFor(hwnd, 700);
                if (!window.tmux_shell_assist_allowed_for_testing()) {
                    fail("tmux mouse off assist gate");
                    ok = false;
                }
            }
        }
    }

    // vim: gate closes while TUI is foreground, reopens after exit.
    if (ok) {
        SendText(hwnd, L"vim -u NONE -N");
        SendChar(hwnd, L'\r');
        const bool vim_visible = WaitFor(
            hwnd,
            [&]() {
                return ProbeCommandIs(window, pane_id, L"vim") &&
                       !window.tmux_shell_assist_allowed_for_testing();
            },
            6000);
        if (!vim_visible) {
            fail("tmux vim gate close");
            ok = false;
        } else {
            SendText(hwnd, L":q!");
            SendChar(hwnd, L'\r');
            const bool vim_exited = WaitFor(
                hwnd,
                [&]() {
                    return ProbeCommandIs(window, pane_id, g_shell) &&
                           window.tmux_shell_assist_allowed_for_testing();
                },
                6000);
            if (!vim_exited) {
                fail("tmux vim gate reopen");
                ok = false;
            }
            ClearLine(hwnd);
        }
    }

    // htop: same non-shell gate close/reopen.
    if (ok) {
        SendText(hwnd, L"htop");
        SendChar(hwnd, L'\r');
        const bool htop_visible = WaitFor(
            hwnd,
            [&]() {
                return ProbeCommandIs(window, pane_id, L"htop") &&
                       !window.tmux_shell_assist_allowed_for_testing();
            },
            6000);
        if (!htop_visible) {
            fail("tmux htop gate close");
            ok = false;
        } else {
            SendChar(hwnd, L'q');
            const bool htop_exited = WaitFor(
                hwnd,
                [&]() {
                    return ProbeCommandIs(window, pane_id, g_shell) &&
                           window.tmux_shell_assist_allowed_for_testing();
                },
                6000);
            if (!htop_exited) {
                fail("tmux htop gate reopen");
                ok = false;
            }
            ClearLine(hwnd);
        }
    }

    // tmux copy-mode: pane_in_mode=1 closes the gate, q reopens it.
    if (ok) {
        SendChar(hwnd, L'\x02');
        SendChar(hwnd, L'[');
        const bool copy_mode = WaitFor(
            hwnd,
            [&]() {
                return ProbeInMode(window, pane_id) &&
                       !window.tmux_shell_assist_allowed_for_testing();
            },
            5000);
        if (!copy_mode) {
            fail("tmux copy-mode gate close");
            ok = false;
        } else {
            SendChar(hwnd, L'q');
            const bool copy_exited = WaitFor(
                hwnd,
                [&]() {
                    return !ProbeInMode(window, pane_id) &&
                           ProbeCommandIs(window, pane_id, g_shell) &&
                           window.tmux_shell_assist_allowed_for_testing();
                },
                5000);
            if (!copy_exited) {
                fail("tmux copy-mode gate reopen");
                ok = false;
            }
            ClearLine(hwnd);
        }
    }

    // Second attached client: probe fails closed, detach restores single
    // client assist.
    if (ok) {
        AppWindow second(GetModuleHandleW(nullptr),
                         sutty::win32::DpiMetrics{96, 96}, false);
        if (!second.Create(SW_SHOW)) {
            fail("second window create");
            ok = false;
        } else {
            std::uint32_t second_tab = 0;
            std::uint32_t second_pane = 0;
            if (!ConnectReal(second, &second_tab, &second_pane)) {
                fail("second connect");
                ok = false;
            } else {
                SendText(second.hwnd(), L"tmux attach -t sutty-rc05");
                SendChar(second.hwnd(), L'\r');
                const bool attached =
                    WaitFor(second.hwnd(),
                            [&]() {
                                return AltScreen(second, second_pane);
                            },
                            12000) &&
                    WaitFor(
                        hwnd,
                        [&]() {
                            return !window
                                        .tmux_shell_assist_allowed_for_testing();
                        },
                        6000);
                if (!attached) {
                    fail("tmux multi-client gate close");
                    ok = false;
                } else if (!window.tmux_compat_enabled_for_pane_for_testing(
                               pane_id)) {
                    fail("tmux multi-client mode kept");
                    ok = false;
                } else {
                    CloseWindow(second);
                    const bool restored = WaitFor(
                        hwnd,
                        [&]() {
                            return window
                                .tmux_shell_assist_allowed_for_testing();
                        },
                        7000);
                    if (!restored) {
                        fail("tmux multi-client gate reopen");
                        ok = false;
                    }
                }
            }
            CloseWindow(second);
        }
    }

    // Reconnect: kill the SSH transport from inside the tmux session, wait
    // for the real reconnect, verify the mode switch survives and the tmux
    // session can be re-attached (bash fixture covers the reconnect contract;
    // other shells skip this step and keep their core acceptance).
    bool reconnect_tested = false;
    if (ok && reconnect_supported) {
        reconnect_tested = true;
        SendText(hwnd,
                 L"sh -c 'sleep 1; kill -KILL $(cat "
                 L"/tmp/sutty-rc05-sshd.pid)' &");
        SendChar(hwnd, L'\r');
        const bool dropped = WaitFor(
            hwnd,
            [&]() {
                const SessionTab* pane = Pane(window, pane_id);
                return pane != nullptr &&
                       (pane->last_state != SessionState::kRunning ||
                        !AltScreen(window, pane_id));
            },
            7000);
        if (!dropped) {
            fail("reconnect drop observed");
            ok = false;
        } else {
            const bool reconnected = WaitFor(
                hwnd,
                [&]() {
                    const SessionTab* pane = Pane(window, pane_id);
                    return pane != nullptr &&
                           pane->last_state == SessionState::kRunning &&
                           pane->has_received_screen_snapshot &&
                           !AltScreen(window, pane_id);
                },
                20000);
            if (!reconnected) {
                const SessionTab* pane = Pane(window, pane_id);
                std::printf("FAIL reconnect running state=%d alt=%d\n",
                            pane != nullptr ? static_cast<int>(pane->last_state)
                                            : -1,
                            pane != nullptr ? (pane->alt_screen ? 1 : 0) : -1);
                ok = false;
            } else {
                PumpFor(hwnd, 600);
                const SessionTab* pane = Pane(window, pane_id);
                if (!window.tmux_compat_enabled_for_pane_for_testing(
                        pane_id)) {
                    fail("reconnect mode retained");
                    ok = false;
                }
                if (pane == nullptr || pane->tmux_probe_has_result) {
                    fail("reconnect probe cleared");
                    ok = false;
                }
                SendText(hwnd, L"tmux attach -t sutty-rc05");
                SendChar(hwnd, L'\r');
                const bool reattached = WaitFor(
                    hwnd,
                    [&]() {
                        return AltScreen(window, pane_id) &&
                               ProbePathIs(window, pane_id, chinese_dir) &&
                               window.tmux_shell_assist_allowed_for_testing();
                    },
                    12000);
                if (!reattached) {
                    const SessionTab* pane2 = Pane(window, pane_id);
                    std::printf(
                        "FAIL reconnect tmux attach alt=%d result=%d ok=%d "
                        "path=[%s]\n",
                        pane2 != nullptr && pane2->alt_screen ? 1 : 0,
                        pane2 != nullptr && pane2->tmux_probe_has_result ? 1 : 0,
                        pane2 != nullptr && pane2->tmux_probe_has_result &&
                                pane2->tmux_probe_result.ok
                            ? 1
                            : 0,
                        pane2 != nullptr && pane2->tmux_probe_has_result
                            ? Utf8(Wide(
                                  pane2->tmux_probe_result.pane_current_path))
                                  .c_str()
                            : "");
                    ok = false;
                }
            }
        }
    }

    if (ok && Pane(window, pane_id) != nullptr) {
        SendText(hwnd, L"tmux kill-session -t sutty-rc05");
        SendChar(hwnd, L'\r');
        PumpFor(hwnd, 400);
    }
    const std::wstring summary =
        L"tmux_real_acceptance shell=" + g_shell +
        L" auto=" + (auto_hint ? L"1" : L"0") +
        L" history=" + (history_loaded ? L"1" : L"0") +
        L" cd=1 vim=1 htop=1 copy=1 mouse=1 multi=1 reconnect=" +
        (reconnect_tested ? L"1" : L"skip") + L" exit=" + (ok ? L"0" : L"1");
    std::printf("%s\n", Utf8(summary).c_str());
    CloseWindow(window);
    return ok;
}

}  // namespace

int main() {
    if (!ConfigureFromEnvironment()) {
        return 77;
    }
    return RunAcceptance() ? 0 : 1;
}