// P4-07 P5-2: Win7 SP1 x64 four-pane real-SSH acceptance.
// Gated by the same SUTTY_TEST_SSH_* variables as app_window_real_session_test;
// returns 77 (skip) when the environment is absent.

#include "app_window.h"
#include "commands.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

using sutty::AppWindow;
using sutty::CommandId;
using sutty::ConnectionDialogResult;
using sutty::ConnectionDraft;
using sutty::ConnectionDialogOutcome;
using sutty::SessionTab;
using sutty::SplitDirection;
using sutty::ssh::SshAuthMethod;
using sutty::session::SessionState;

namespace {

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
    return true;
}

bool PaneReady(const AppWindow& window, std::uint32_t pane_id) {
    const SessionTab* pane = window.session_pane_for_testing(pane_id);
    return pane != nullptr && pane->worker != nullptr &&
           pane->last_state == SessionState::kRunning &&
           pane->has_received_screen_snapshot &&
           pane->grid_columns > 0 && pane->grid_rows > 0;
}

bool ClickPane(AppWindow* window, std::uint32_t tab_id, std::uint32_t pane_id) {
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

bool SplitAndWait(AppWindow* window, std::uint32_t tab_id,
                  std::size_t expected_count, CommandId command,
                  std::uint32_t* new_focus, const char* fail) {
    SendMessageW(window->hwnd(), WM_COMMAND,
                 static_cast<WPARAM>(command), 0);
    PumpOnce();
    const std::uint32_t focus = window->active_focused_pane_id_for_testing();
    if (focus == 0 || window->pane_count_for_tab_for_testing(tab_id) !=
                          expected_count) {
        std::printf("FAIL %s insert\n", fail);
        return false;
    }
    if (!WaitFor(window->hwnd(),
                 [&]() { return PaneReady(*window, focus); }, 20000)) {
        std::printf("FAIL %s worker ready\n", fail);
        return false;
    }
    *new_focus = focus;
    return true;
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
        // Use the production new-session command so the first tab is created
        // through the same dialog -> draft -> worker path as a real user.
        SendMessageW(window.hwnd(), WM_COMMAND,
                     static_cast<WPARAM>(CommandId::kFileNewSession), 0);
        PumpOnce();
        const std::uint32_t tab_id = window.active_tab_id_for_testing();
        const std::uint32_t primary = window.active_focused_pane_id_for_testing();
        if (window.session_tab_count_for_testing() != 1 || tab_id == 0 ||
            primary == 0 ||
            !WaitFor(window.hwnd(),
                     [&]() {
                         const SessionTab* ready =
                             window.session_pane_for_testing(primary);
                         return PaneReady(window, primary) ||
                                (ready != nullptr &&
                                 ready->last_state == SessionState::kFailed);
                     }, 15000)) {
            const SessionTab* pane = window.session_pane_for_testing(primary);
            std::wstring detail;
            int error_code = -1;
            if (pane != nullptr && pane->worker != nullptr) {
                const sutty::session::SessionStatus st = pane->worker->status();
                detail = st.error.detail;
                error_code = static_cast<int>(st.error.code);
            }
            std::printf(
                "FAIL primary ready tabs=%u tab=%u primary=%u pane=%d "
                "worker=%d state=%d snapshot=%d host_key=%u code=%d "
                "detail=%ls status=%ls\n",
                window.session_tab_count_for_testing(), tab_id, primary,
                pane != nullptr ? 1 : 0,
                pane != nullptr && pane->worker != nullptr ? 1 : 0,
                pane != nullptr ? static_cast<int>(pane->last_state) : -1,
                pane != nullptr ? (pane->has_received_screen_snapshot ? 1 : 0) : -1,
                g_host_key_prompts, error_code, detail.c_str(),
                window.status_text_for_testing().c_str());
            break;
        }

        // 2 panes: split right from primary.
        std::uint32_t p2 = 0;
        if (!SplitAndWait(&window, tab_id, 2, CommandId::kSessionSplitRight,
                          &p2, "split right") ||
            p2 == primary) {
            break;
        }

        // 3 panes: split the new right pane down.
        std::uint32_t p3 = 0;
        if (!SplitAndWait(&window, tab_id, 3, CommandId::kSessionSplitDown,
                          &p3, "split down") ||
            p3 == primary || p3 == p2) {
            break;
        }

        // 4 panes: refocus the full-height left pane and split it down to
        // complete the 2x2 grid.
        if (!ClickPane(&window, tab_id, primary)) {
            puts("FAIL focus primary for fourth pane");
            break;
        }
        std::uint32_t p4 = 0;
        if (!SplitAndWait(&window, tab_id, 4, CommandId::kSessionSplitDown,
                          &p4, "split primary down") ||
            p4 == primary || p4 == p2 || p4 == p3) {
            break;
        }

        const std::uint32_t panes[4] = {primary, p2, p3, p4};
        bool geometry_ok = window.pane_divider_count_for_testing(tab_id) > 0;
        for (int i = 0; i < 4 && geometry_ok; ++i) {
            const RECT rect = window.pane_rect_for_testing(tab_id, panes[i]);
            if (rect.right <= rect.left || rect.bottom <= rect.top ||
                panes[0] == panes[i] && i > 0) {
                geometry_ok = false;
            }
        }
        if (!geometry_ok) {
            puts("FAIL four-pane geometry");
            break;
        }

        // Focus switching by pane click must follow every pane and update the
        // status bar with that pane's connection identity.
        bool focus_ok = true;
        for (int i = 0; i < 4; ++i) {
            const bool clicked = ClickPane(&window, tab_id, panes[i]);
            const std::uint32_t focused =
                window.active_focused_pane_id_for_testing();
            const std::wstring status = window.status_text_for_testing();
            const SessionTab* vp = window.session_pane_for_testing(panes[i]);
            if (!clicked || focused != panes[i] ||
                status.find(g_host) == std::wstring::npos) {
                std::printf(
                    "FAIL focus switching i=%d pane=%u clicked=%d focused=%u "
                    "status=%ls host=%ls worker=%d state=%d ret=%d\n",
                    i, panes[i], clicked ? 1 : 0, focused, status.c_str(),
                    vp != nullptr ? vp->connection_host.c_str() : L"<null>",
                    vp != nullptr && vp->worker != nullptr ? 1 : 0,
                    vp != nullptr ? static_cast<int>(vp->last_state) : -1,
                    vp != nullptr ? (vp->pane_retired ? 1 : 0) : -1);
                focus_ok = false;
                break;
            }
        }
        if (!focus_ok) {
            break;
        }

        // Resize: all four panes must be laid out again and at least one pane
        // grid must grow with the larger window.
        RECT window_rect{};
        GetWindowRect(window.hwnd(), &window_rect);
        RECT before_rects[4];
        unsigned before_columns[4] = {};
        for (int i = 0; i < 4; ++i) {
            before_rects[i] = window.pane_rect_for_testing(tab_id, panes[i]);
            before_columns[i] =
                window.pane_grid_for_testing(tab_id, panes[i]).columns;
        }
        SetWindowPos(window.hwnd(), nullptr, 0, 0,
                     (window_rect.right - window_rect.left) + 240,
                     (window_rect.bottom - window_rect.top) + 140,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        PumpOnce();
        bool resize_ok = true;
        bool grid_grew = false;
        for (int i = 0; i < 4; ++i) {
            const RECT rect = window.pane_rect_for_testing(tab_id, panes[i]);
            if (rect.right <= rect.left || rect.bottom <= rect.top ||
                (rect.right - rect.left) < (before_rects[i].right - before_rects[i].left)) {
                resize_ok = false;
                break;
            }
            const unsigned columns =
                window.pane_grid_for_testing(tab_id, panes[i]).columns;
            if (columns > before_columns[i]) {
                grid_grew = true;
            }
        }
        if (!resize_ok || !grid_grew) {
            puts("FAIL resize relayout");
            break;
        }

        // Close three panes from the focused pane; each close must remove the
        // focused leaf and leave the remaining focus valid.
        const std::uint32_t to_close[3] = {p3, p2, p4};
        std::size_t remaining = 4;
        bool close_ok = true;
        for (int i = 0; i < 3; ++i) {
            if (!ClickPane(&window, tab_id, to_close[i])) {
                close_ok = false;
                break;
            }
            SendMessageW(window.hwnd(), WM_COMMAND,
                         static_cast<WPARAM>(CommandId::kSessionClosePane), 0);
            PumpOnce();
            --remaining;
            if (window.pane_count_for_tab_for_testing(tab_id) != remaining ||
                window.active_focused_pane_id_for_testing() == 0 ||
                window.session_pane_for_testing(to_close[i]) != nullptr) {
                close_ok = false;
                break;
            }
        }
        if (!close_ok || remaining != 1 ||
            window.active_focused_pane_id_for_testing() != primary) {
            puts("FAIL close panes");
            break;
        }

        std::printf(
            "pane_real_acceptance panes=4 focus=1 resize=1 close=1 "
            "host_key=%u exit=0\n",
            g_host_key_prompts);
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
        std::printf("pane_real_acceptance skip=1 exit=77\n");
        return 77;
    }
    return RunAcceptance() ? 0 : 1;
}