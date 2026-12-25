#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <utility>

#include "connection_dialog.h"
#include "connection_dialog_layout.h"

namespace {

constexpr wchar_t kDialogTitle[] = L"新建连接 - sutty";
constexpr int kDialogWaitMs = 10000;
constexpr int kScenarioWatchdogMs = 15000;
constexpr int kWatchdogCloseAttemptsMs = 5000;

// Test automation addresses mirroring the private Win32 template.
constexpr int kHostEdit = 1002;
constexpr int kPortEdit = 1004;
constexpr int kUserEdit = 1006;
constexpr int kAuthCombo = 1008;
constexpr int kPasswordLabel = 1009;
constexpr int kPasswordEdit = 1010;
constexpr int kKeyLabel = 1011;
constexpr int kKeyEdit = 1012;
constexpr int kPassphraseEdit = 1014;
constexpr int kErrorText = 1015;
constexpr int kSubtitleText = 1017;
constexpr int kBrowseButton = 1018;
constexpr int kProxyTypeLabel = 1021;
constexpr int kProxyTypeCombo = 1022;
constexpr int kProxyHostLabel = 1023;
constexpr int kProxyHostEdit = 1024;
constexpr int kProxyPortEdit = 1026;
constexpr int kProxyAuthLabel = 1027;
constexpr int kProxyAuthCombo = 1028;
constexpr int kProxyUsernameEdit = 1030;
constexpr int kProxyPasswordEdit = 1032;
constexpr int kJumpHostEdit = 1035;
constexpr int kJumpPortEdit = 1037;
constexpr int kJumpUserEdit = 1039;
constexpr int kJumpAuthCombo = 1041;
constexpr int kJumpPasswordEdit = 1043;
constexpr int kJumpKeyEdit = 1045;
constexpr int kJumpBrowseButton = 1046;
constexpr int kJumpPassphraseEdit = 1048;
constexpr int kChainList = 1049;
constexpr int kAddProxyButton = 1050;
constexpr int kAddJumpButton = 1051;
constexpr int kDeleteNodeButton = 1052;
constexpr int kMoveUpButton = 1053;
constexpr int kMoveDownButton = 1054;
constexpr int kChainHint = 1055;
constexpr int kChainTitle = 1056;

constexpr int kOkButton = IDOK;
constexpr int kCancelButton = IDCANCEL;

struct ScenarioResult {
    bool found = false;
    bool template_units = false;
    bool password_masked = false;
    bool chain_oom_error = false;
    bool publickey_linkage = false;
    bool auth_secret_switch = false;
    bool browse_hidden = false;
    bool tab_order = false;
    bool tab_key = false;
    bool button_focus_ignored = false;
    bool enter_accepted = false;
    bool escape_canceled = false;
    bool layout_clamped = false;
    bool auth_size_preserved = false;
    bool scroll_works = false;
    bool scroll_button_wheel = false;
    bool scroll_error_visible = false;
    bool scroll_footer_fixed = false;
    bool scroll_header_fixed = false;
    bool scroll_footer_position = false;
    bool background_system = false;
    bool validation_error = false;
    bool error_focus_host = false;
    bool password_focus_initial = false;
    bool host_focus_initial = false;
    bool focus_prefill = false;
    bool initial_notice_visible = false;
    bool notice_prefill = false;
    bool chain_initial_hidden = false;
    bool proxy_add_reveal = false;
    bool proxy_default_port = false;
    bool proxy_auth_hidden = false;
    bool proxy_auth_reveal = false;
    bool proxy_password_masked = false;
    bool proxy_auth_secret_clear = false;
    bool chain_tab_order = false;
    bool proxy_validation_host = false;
    bool proxy_validation_port = false;
    bool proxy_prefill_switch = false;
    bool jump_add_reveal = false;
    bool jump_labels = false;
    bool jump_password_masked = false;
    bool jump_tab_order = false;
    bool jump_auth_switch = false;
    bool chain_switch_commit = false;
    bool chain_reorder = false;
    bool chain_limit = false;
    bool chain_limit_proxy_only = false;
    bool chain_error_select_second = false;
    bool chain_auth_keep = false;
    bool chain_port_guard_proxy = false;
    bool chain_port_guard_jump = false;
};

struct DriverContext {
    int scenario = 0;
    ScenarioResult result;
};

bool AllowHiddenDialogForHeadlessGuest() {
    wchar_t value[8] = {};
    const DWORD length = GetEnvironmentVariableW(
        L"SUTTY_TEST_ALLOW_HIDDEN_DIALOG", value,
        static_cast<DWORD>(std::size(value)));
    return length == 1 && value[0] == L'1';
}

HWND FindDialogForCurrentProcess() {
    struct Context {
        HWND found = nullptr;
        DWORD pid = GetCurrentProcessId();
    } context;
    EnumWindows(
        [](HWND window, LPARAM parameter) -> BOOL {
            Context* state = reinterpret_cast<Context*>(parameter);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid != state->pid) {
                return TRUE;
            }
            wchar_t class_name[64] = {};
            const int class_length = GetClassNameW(
                window, class_name, static_cast<int>(std::size(class_name)));
            if (class_length <= 0 ||
                std::wcscmp(class_name, L"#32770") != 0) {
                return TRUE;
            }
            wchar_t title[128] = {};
            if (GetWindowTextW(window, title,
                               static_cast<int>(std::size(title))) == 0 ||
                std::wcscmp(title, kDialogTitle) != 0) {
                return TRUE;
            }
            if (!IsWindowVisible(window) &&
                !AllowHiddenDialogForHeadlessGuest()) {
                return TRUE;
            }
            state->found = window;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&context));
    return context.found;
}

bool WaitForDialog(HWND* dialog, int wait_ms) {
    *dialog = nullptr;
    for (int elapsed_ms = 0; elapsed_ms < wait_ms; elapsed_ms += 20) {
        HWND found = FindDialogForCurrentProcess();
        if (found != nullptr) {
            *dialog = found;
            return true;
        }
        Sleep(20);
    }
    return false;
}

int CloseDialogsForCurrentProcess() {
    struct Context {
        DWORD pid = GetCurrentProcessId();
        int posted = 0;
    } context;
    EnumWindows(
        [](HWND window, LPARAM parameter) -> BOOL {
            Context* state = reinterpret_cast<Context*>(parameter);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid != state->pid) {
                return TRUE;
            }
            wchar_t class_name[64] = {};
            const int class_length = GetClassNameW(
                window, class_name, static_cast<int>(std::size(class_name)));
            if (class_length <= 0 ||
                std::wcscmp(class_name, L"#32770") != 0) {
                return TRUE;
            }
            wchar_t title[128] = {};
            if (GetWindowTextW(window, title,
                               static_cast<int>(std::size(title))) == 0 ||
                std::wcscmp(title, kDialogTitle) != 0) {
                return TRUE;
            }
            if (!IsWindowVisible(window) &&
                !AllowHiddenDialogForHeadlessGuest()) {
                return TRUE;
            }
            if (PostMessageW(window, WM_CLOSE, 0, 0)) {
                ++state->posted;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&context));
    return context.posted;
}

std::wstring ReadEnvironmentVariable(const wchar_t* name) {
    wchar_t buffer[64] = {};
    const DWORD length = GetEnvironmentVariableW(
        name, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return {};
    }
    return std::wstring(buffer, length);
}

bool ParseDialogWaitMs(const std::wstring& text, int* wait_ms) {
    if (text.empty()) {
        return false;
    }
    long long parsed = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        parsed = parsed * 10 + (ch - L'0');
        if (parsed > std::numeric_limits<int>::max()) {
            return false;
        }
    }
    *wait_ms = static_cast<int>(parsed);
    return true;
}

void SetText(HWND dialog, int id, const wchar_t* text) {
    SetDlgItemTextW(dialog, id, text);
}

std::wstring GetText(HWND dialog, int id) {
    wchar_t buffer[512] = {};
    GetDlgItemTextW(dialog, id, buffer, static_cast<int>(std::size(buffer)));
    return std::wstring(buffer);
}

bool Visible(HWND dialog, int id) {
    HWND control = GetDlgItem(dialog, id);
    if (control == nullptr) {
        return false;
    }
    if (AllowHiddenDialogForHeadlessGuest()) {
        const LONG_PTR style = GetWindowLongPtrW(control, GWL_STYLE);
        return (style & WS_VISIBLE) != 0;
    }
    return IsWindowVisible(control) != FALSE;
}

bool RowsSeparated(HWND dialog, int upper_id, int lower_id) {
    HWND upper = GetDlgItem(dialog, upper_id);
    HWND lower = GetDlgItem(dialog, lower_id);
    RECT upper_rect = {};
    RECT lower_rect = {};
    return upper != nullptr && lower != nullptr &&
           GetWindowRect(upper, &upper_rect) &&
           GetWindowRect(lower, &lower_rect) &&
           upper_rect.bottom <= lower_rect.top;
}

bool FocusedControlIs(HWND dialog, int control_id) {
    const DWORD thread_id = GetWindowThreadProcessId(dialog, nullptr);
    GUITHREADINFO info = {};
    info.cbSize = sizeof(info);
    return thread_id != 0 && GetGUIThreadInfo(thread_id, &info) != FALSE &&
           info.hwndFocus == GetDlgItem(dialog, control_id);
}

bool IsEnabled(HWND dialog, int id) {
    HWND control = GetDlgItem(dialog, id);
    return control != nullptr && IsWindowEnabled(control) != FALSE;
}

int ListCount(HWND dialog) {
    return static_cast<int>(
        SendDlgItemMessageW(dialog, kChainList, LB_GETCOUNT, 0, 0));
}

int ListSelection(HWND dialog) {
    return static_cast<int>(
        SendDlgItemMessageW(dialog, kChainList, LB_GETCURSEL, 0, 0));
}

std::wstring ListItemText(HWND dialog, int index) {
    const LRESULT length = SendDlgItemMessageW(
        dialog, kChainList, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0);
    if (length <= 0) {
        return {};
    }
    std::wstring text(static_cast<std::size_t>(length), L'\0');
    SendDlgItemMessageW(dialog, kChainList, LB_GETTEXT,
                        static_cast<WPARAM>(index),
                        reinterpret_cast<LPARAM>(text.data()));
    return text;
}

void ClickButton(HWND dialog, int id) {
    HWND button = GetDlgItem(dialog, id);
    if (button != nullptr) {
        SendMessageW(button, BM_CLICK, 0, 0);
        Sleep(150);
    }
}

void SelectListItem(HWND dialog, int index) {
    SendDlgItemMessageW(dialog, kChainList, LB_SETCURSEL,
                        static_cast<WPARAM>(index), 0);
    HWND list = GetDlgItem(dialog, kChainList);
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kChainList, LBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(list));
    Sleep(150);
}

void SelectCombo(HWND dialog, int id, int index) {
    SendDlgItemMessageW(dialog, id, CB_SETCURSEL, static_cast<WPARAM>(index),
                        0);
    HWND control = GetDlgItem(dialog, id);
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(control));
    Sleep(150);
}

void FillSshFields(HWND dialog, const wchar_t* host, const wchar_t* user,
                   const wchar_t* password) {
    SetText(dialog, kHostEdit, host);
    SetText(dialog, kPortEdit, L"22");
    SetText(dialog, kUserEdit, user);
    SetText(dialog, kPasswordEdit, password);
}

bool BasicProxyHidden(HWND dialog) {
    return Visible(dialog, kChainTitle) && Visible(dialog, kChainList) &&
           Visible(dialog, kAddProxyButton) && Visible(dialog, kAddJumpButton) &&
           !Visible(dialog, kProxyTypeCombo) &&
           !Visible(dialog, kProxyHostEdit) &&
           !Visible(dialog, kProxyPortEdit) &&
           !Visible(dialog, kProxyAuthCombo) &&
           !Visible(dialog, kProxyUsernameEdit) &&
           !Visible(dialog, kJumpHostEdit) &&
           !Visible(dialog, kJumpAuthCombo) &&
           !Visible(dialog, kJumpPasswordEdit);
}

void DriveFocusPassword(DriverContext* context, HWND dialog) {
    context->result.focus_prefill =
        GetText(dialog, kHostEdit) == L"prefill.example" &&
        GetText(dialog, kPortEdit) == L"50022" &&
        GetText(dialog, kUserEdit) == L"jm" &&
        GetText(dialog, kPasswordEdit).empty();
    context->result.password_focus_initial =
        FocusedControlIs(dialog, kPasswordEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveFocusHostDefault(DriverContext* context, HWND dialog) {
    context->result.host_focus_initial =
        FocusedControlIs(dialog, kHostEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

constexpr wchar_t kExpectedInitialNotice[] =
    L"不支持 PuTTY .ppk 私钥，请改用 OpenSSH/PEM 私钥或密码";

void DriveInitialNoticeFallback(DriverContext* context, HWND dialog) {
    context->result.initial_notice_visible =
        GetText(dialog, kErrorText) == kExpectedInitialNotice;
    context->result.notice_prefill =
        GetText(dialog, kHostEdit) == L"prefill.example" &&
        GetText(dialog, kPortEdit) == L"50022" &&
        GetText(dialog, kUserEdit) == L"jm" &&
        GetText(dialog, kPasswordEdit) == L"pipe-secret";
    context->result.password_focus_initial =
        FocusedControlIs(dialog, kPasswordEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveAccepted(DriverContext* context, HWND dialog) {
    SetText(dialog, kHostEdit, L"example.com");
    SetText(dialog, kPortEdit, L"2222");
    SetText(dialog, kUserEdit, L"demo");
    SetText(dialog, kPasswordEdit, L"secret");

    context->result.chain_initial_hidden = BasicProxyHidden(dialog);
    HWND password = GetDlgItem(dialog, kPasswordEdit);
    context->result.password_masked =
        password != nullptr &&
        (GetWindowLongPtrW(password, GWL_STYLE) & ES_PASSWORD) != 0 &&
        SendMessageW(password, EM_GETPASSWORDCHAR, 0, 0) != 0;
    context->result.browse_hidden = !Visible(dialog, kBrowseButton);

    HWND host = GetDlgItem(dialog, kHostEdit);
    HWND next = GetNextDlgTabItem(dialog, host, FALSE);
    context->result.tab_order = next == GetDlgItem(dialog, kPortEdit);
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DrivePublicKey(DriverContext* context, HWND dialog) {
    SetText(dialog, kHostEdit, L"key.example.com");
    SetText(dialog, kPortEdit, L"22");
    SetText(dialog, kUserEdit, L"keyuser");
    SelectCombo(dialog, kAuthCombo, 1);
    context->result.publickey_linkage =
        !Visible(dialog, kPasswordEdit) && Visible(dialog, kKeyEdit) &&
        Visible(dialog, kBrowseButton) && Visible(dialog, kPassphraseEdit);
    SetText(dialog, kKeyEdit, L"C:\\keys\\id_rsa");
    SetText(dialog, kPassphraseEdit, L"phrase");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveValidation(DriverContext* context, HWND dialog) {
    SetText(dialog, kHostEdit, L"");
    SetText(dialog, kPortEdit, L"22");
    SetText(dialog, kUserEdit, L"demo");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    context->result.validation_error = !GetText(dialog, kErrorText).empty();
    context->result.error_focus_host = FocusedControlIs(dialog, kHostEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveEnter(DriverContext* context, HWND dialog) {
    SetText(dialog, kHostEdit, L"enter.example.com");
    SetText(dialog, kPortEdit, L"22");
    SetText(dialog, kUserEdit, L"enteruser");
    SetText(dialog, kPasswordEdit, L"secret");
    PostMessageW(dialog, WM_KEYDOWN, VK_RETURN, 0);
    Sleep(1000);
    context->result.enter_accepted = !IsWindow(dialog);
    if (IsWindow(dialog)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
    }
}

void DriveEscape(DriverContext* context, HWND dialog) {
    PostMessageW(dialog, WM_KEYDOWN, VK_ESCAPE, 0);
    Sleep(1000);
    context->result.escape_canceled = !IsWindow(dialog);
    if (IsWindow(dialog)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
    }
}

void DriveTab(DriverContext* context, HWND dialog) {
    HWND host = GetDlgItem(dialog, kHostEdit);
    HWND port = GetDlgItem(dialog, kPortEdit);
    if (host == nullptr || port == nullptr) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    PostMessageW(host, WM_KEYDOWN, VK_TAB, 0);
    Sleep(500);
    context->result.tab_key = FocusedControlIs(dialog, kPortEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveButtonFocus(DriverContext* context, HWND dialog) {
    SetText(dialog, kHostEdit, L"focus.example.com");
    SetText(dialog, kPortEdit, L"22");
    SetText(dialog, kUserEdit, L"focususer");
    SetText(dialog, kPasswordEdit, L"secret");
    HWND ok = GetDlgItem(dialog, kOkButton);
    HWND cancel = GetDlgItem(dialog, kCancelButton);
    if (ok == nullptr || cancel == nullptr) {
        PostMessageW(dialog, WM_COMMAND, MAKEWPARAM(kCancelButton, BN_CLICKED),
                     0);
        return;
    }
    PostMessageW(dialog, WM_COMMAND, MAKEWPARAM(kOkButton, BN_SETFOCUS),
                 reinterpret_cast<LPARAM>(ok));
    Sleep(300);
    const bool ok_focus_ignored = IsWindow(dialog) != FALSE;
    if (IsWindow(dialog)) {
        PostMessageW(dialog, WM_COMMAND,
                     MAKEWPARAM(kCancelButton, BN_SETFOCUS),
                     reinterpret_cast<LPARAM>(cancel));
        Sleep(300);
    }
    context->result.button_focus_ignored =
        ok_focus_ignored && IsWindow(dialog) != FALSE;
    if (IsWindow(dialog)) {
        PostMessageW(dialog, WM_COMMAND, MAKEWPARAM(kCancelButton, BN_CLICKED),
                     0);
    }
}

void DriveLayoutClamp(DriverContext* context, HWND dialog) {
    RECT current = {};
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    HMONITOR monitor = MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || GetMonitorInfoW(monitor, &info) == FALSE ||
        !GetWindowRect(dialog, &current)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    const int width = current.right - current.left;
    const int height = current.bottom - current.top;
    const int x = info.rcWork.left + 20;
    const int y = info.rcWork.bottom - height + 80;
    if (!SetWindowPos(dialog, nullptr, x, y, width, height,
                      SWP_NOZORDER | SWP_NOACTIVATE)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    RECT resized = {};
    if (GetWindowRect(dialog, &resized)) {
        context->result.auth_size_preserved = true;
    }
    SelectCombo(dialog, kAuthCombo, 1);
    RECT after = {};
    if (GetWindowRect(dialog, &after)) {
        context->result.auth_size_preserved =
            context->result.auth_size_preserved &&
            (after.right - after.left) == (resized.right - resized.left) &&
            (after.bottom - after.top) == (resized.bottom - resized.top);
        context->result.layout_clamped =
            after.left >= info.rcWork.left && after.top >= info.rcWork.top &&
            after.right <= info.rcWork.right &&
            after.bottom <= info.rcWork.bottom;
    }
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveScroll(DriverContext* context, HWND dialog) {
    RECT current = {};
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    HMONITOR monitor = MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || GetMonitorInfoW(monitor, &info) == FALSE ||
        !GetWindowRect(dialog, &current)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    const int width = current.right - current.left;
    const int x = info.rcWork.left + 20;
    const int y = info.rcWork.top + 40;
    const int height = 360;
    if (!SetWindowPos(dialog, nullptr, x, y, width, height,
                      SWP_NOZORDER | SWP_NOACTIVATE)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    HWND host = GetDlgItem(dialog, kHostEdit);
    HWND ok = GetDlgItem(dialog, kOkButton);
    HWND subtitle = GetDlgItem(dialog, kSubtitleText);
    RECT host_before = {};
    RECT ok_before = {};
    RECT subtitle_before = {};
    if (host == nullptr || ok == nullptr || subtitle == nullptr ||
        !GetWindowRect(host, &host_before) ||
        !GetWindowRect(ok, &ok_before) ||
        !GetWindowRect(subtitle, &subtitle_before)) {
        PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
        return;
    }
    SendMessageW(dialog, WM_MOUSEWHEEL,
                 MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), 0);
    Sleep(250);
    RECT host_after = {};
    RECT ok_after = {};
    RECT subtitle_after = {};
    if (GetWindowRect(host, &host_after) && GetWindowRect(ok, &ok_after) &&
        GetWindowRect(subtitle, &subtitle_after)) {
        RECT client = {};
        RECT host_client = host_after;
        RECT ok_client = ok_after;
        GetClientRect(dialog, &client);
        MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&host_client), 2);
        MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&ok_client), 2);
        context->result.scroll_works = host_after.top < host_before.top;
        context->result.scroll_footer_fixed = ok_after.top == ok_before.top;
        context->result.scroll_header_fixed =
            subtitle_after.top == subtitle_before.top;
        const int footer_margin = client.bottom - ok_client.bottom;
        context->result.scroll_footer_position =
            footer_margin >= 0 && footer_margin <= 80 &&
            ok_client.bottom <= client.bottom &&
            host_client.bottom <= ok_client.top;

        SendMessageW(dialog, WM_MOUSEWHEEL,
                     MAKEWPARAM(0, static_cast<WORD>(WHEEL_DELTA)), 0);
        Sleep(200);
        RECT host_before_button_wheel = {};
        HWND cancel = GetDlgItem(dialog, kCancelButton);
        if (GetWindowRect(host, &host_before_button_wheel) &&
            cancel != nullptr) {
            SetFocus(cancel);
            SendMessageW(cancel, WM_MOUSEWHEEL,
                         MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), 0);
            Sleep(200);
            RECT host_after_button_wheel = {};
            if (GetWindowRect(host, &host_after_button_wheel)) {
                context->result.scroll_button_wheel =
                    host_after_button_wheel.top < host_before_button_wheel.top;
            }
        }
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kOkButton, BN_CLICKED), 0);
        Sleep(250);
        HWND error = GetDlgItem(dialog, kErrorText);
        RECT error_rect = {};
        RECT subtitle_after_error = {};
        RECT ok_after_error = {};
        if (error != nullptr && GetWindowRect(error, &error_rect) &&
            GetWindowRect(subtitle, &subtitle_after_error) &&
            GetWindowRect(ok, &ok_after_error)) {
            MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&error_rect), 2);
            MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&subtitle_after_error), 2);
            MapWindowPoints(HWND_DESKTOP, dialog, reinterpret_cast<POINT*>(&ok_after_error), 2);
            context->result.scroll_error_visible =
                error_rect.top >= subtitle_after_error.bottom &&
                error_rect.bottom <= ok_after_error.top;
        }
    }
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveAddProxyAccepted(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"proxy.example.com", L"demo", L"secret");
    context->result.chain_initial_hidden = BasicProxyHidden(dialog);
    ClickButton(dialog, kAddProxyButton);
    context->result.proxy_add_reveal =
        ListCount(dialog) == 1 && ListSelection(dialog) == 0 &&
        Visible(dialog, kProxyTypeCombo) && Visible(dialog, kProxyHostEdit) &&
        Visible(dialog, kProxyPortEdit) && Visible(dialog, kProxyAuthCombo) &&
        !Visible(dialog, kProxyUsernameEdit) &&
        !Visible(dialog, kProxyPasswordEdit) &&
        !Visible(dialog, kJumpHostEdit) &&
        SendDlgItemMessageW(dialog, kProxyTypeCombo, CB_GETCURSEL, 0, 0) ==
            0 &&
        GetText(dialog, kChainHint) ==
            L"节点共 1 个（跳板 0，代理 1）";
    context->result.proxy_default_port = GetText(dialog, kProxyPortEdit) == L"8080";
    context->result.proxy_auth_hidden =
        !Visible(dialog, kProxyUsernameEdit) &&
        !Visible(dialog, kProxyPasswordEdit);
    HWND auth = GetDlgItem(dialog, kAuthCombo);
    HWND password = GetDlgItem(dialog, kPasswordEdit);
    HWND list = GetDlgItem(dialog, kChainList);
    HWND add_proxy = GetDlgItem(dialog, kAddProxyButton);
    HWND add_jump = GetDlgItem(dialog, kAddJumpButton);
    context->result.chain_tab_order =
        auth != nullptr && password != nullptr && list != nullptr &&
        add_proxy != nullptr && add_jump != nullptr &&
        GetNextDlgTabItem(dialog, auth, FALSE) == password &&
        GetNextDlgTabItem(dialog, password, FALSE) == list &&
        GetNextDlgTabItem(dialog, list, FALSE) == add_proxy &&
        GetNextDlgTabItem(dialog, add_proxy, FALSE) == add_jump;
    SetText(dialog, kProxyHostEdit, L"proxy.example.test");
    SetText(dialog, kProxyPortEdit, L"3128");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveAddProxyAuthAccepted(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"socks.example.com", L"demo", L"secret");
    ClickButton(dialog, kAddProxyButton);
    SelectCombo(dialog, kProxyTypeCombo, 1);
    context->result.proxy_default_port =
        GetText(dialog, kProxyPortEdit) == L"1080";
    SetText(dialog, kProxyHostEdit, L"socks.example.test");
    SelectCombo(dialog, kProxyAuthCombo, 1);
    HWND proxy_password = GetDlgItem(dialog, kProxyPasswordEdit);
    context->result.proxy_auth_reveal =
        Visible(dialog, kProxyUsernameEdit) && Visible(dialog, kProxyPasswordEdit);
    context->result.proxy_password_masked =
        proxy_password != nullptr &&
        (GetWindowLongPtrW(proxy_password, GWL_STYLE) & ES_PASSWORD) != 0 &&
        SendMessageW(proxy_password, EM_GETPASSWORDCHAR, 0, 0) != 0;
    SetText(dialog, kProxyUsernameEdit, L"proxy-user");
    SetText(dialog, kProxyPasswordEdit, L"old-secret");
    SelectCombo(dialog, kProxyAuthCombo, 0);
    context->result.proxy_auth_secret_clear =
        !Visible(dialog, kProxyPasswordEdit) &&
        GetText(dialog, kProxyPasswordEdit).empty();
    SelectCombo(dialog, kProxyAuthCombo, 1);
    SetText(dialog, kProxyUsernameEdit, L"proxy-user");
    SetText(dialog, kProxyPasswordEdit, L"proxy-secret");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveProxyValidation(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"proxy-validation.example.com", L"demo", L"secret");
    ClickButton(dialog, kAddProxyButton);
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    context->result.proxy_validation_host =
        !GetText(dialog, kErrorText).empty() &&
        FocusedControlIs(dialog, kProxyHostEdit);
    SetText(dialog, kProxyHostEdit, L"proxy.example.test");
    SetText(dialog, kProxyPortEdit, L"0");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    const std::wstring port_error = GetText(dialog, kErrorText);
    context->result.proxy_validation_port =
        port_error.find(L"代理端口必须是") != std::wstring::npos &&
        FocusedControlIs(dialog, kProxyPortEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DrivePrefilledChain(DriverContext* context, HWND dialog) {
    context->result.proxy_prefill_switch =
        Visible(dialog, kProxyHostEdit) && Visible(dialog, kProxyUsernameEdit) &&
        Visible(dialog, kProxyPasswordEdit) && !Visible(dialog, kJumpHostEdit) &&
        ListCount(dialog) == 2 && ListSelection(dialog) == 0 &&
        GetText(dialog, kProxyHostEdit) == L"socks.example.test" &&
        GetText(dialog, kProxyPortEdit) == L"1080" &&
        GetText(dialog, kProxyUsernameEdit) == L"proxy-user" &&
        GetText(dialog, kProxyPasswordEdit) == L"proxy-secret" &&
        SendDlgItemMessageW(dialog, kProxyTypeCombo, CB_GETCURSEL, 0, 0) == 1 &&
        SendDlgItemMessageW(dialog, kProxyAuthCombo, CB_GETCURSEL, 0, 0) == 1;
    SelectListItem(dialog, 1);
    context->result.jump_add_reveal =
        Visible(dialog, kJumpHostEdit) && Visible(dialog, kJumpAuthCombo) &&
        !Visible(dialog, kJumpPasswordEdit) && Visible(dialog, kJumpKeyEdit) &&
        Visible(dialog, kJumpBrowseButton) &&
        Visible(dialog, kJumpPassphraseEdit) &&
        !Visible(dialog, kProxyHostEdit) &&
        GetText(dialog, kJumpHostEdit) == L"jump.example.test" &&
        GetText(dialog, kJumpPortEdit) == L"2222" &&
        GetText(dialog, kJumpUserEdit) == L"jumper" &&
        GetText(dialog, kJumpKeyEdit) == L"C:\\keys\\jump_ed25519" &&
        GetText(dialog, kJumpPassphraseEdit) == L"jump-key-passphrase" &&
        SendDlgItemMessageW(dialog, kJumpAuthCombo, CB_GETCURSEL, 0, 0) == 1;
    context->result.jump_labels =
        GetText(dialog, kChainHint) ==
            L"节点共 2 个（跳板 1，代理 1）";
    SelectListItem(dialog, 0);
    context->result.proxy_prefill_switch =
        context->result.proxy_prefill_switch &&
        Visible(dialog, kProxyHostEdit) &&
        GetText(dialog, kProxyHostEdit) == L"socks.example.test" &&
        GetText(dialog, kProxyPasswordEdit) == L"proxy-secret";
    SelectListItem(dialog, 1);
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveAddJumpAccepted(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"jump-target.example.com", L"target-user",
                  L"target-secret");
    context->result.chain_initial_hidden = BasicProxyHidden(dialog);
    ClickButton(dialog, kAddJumpButton);
    context->result.jump_add_reveal =
        ListCount(dialog) == 1 && ListSelection(dialog) == 0 &&
        Visible(dialog, kJumpHostEdit) && Visible(dialog, kJumpPortEdit) &&
        Visible(dialog, kJumpUserEdit) && Visible(dialog, kJumpAuthCombo) &&
        Visible(dialog, kJumpPasswordEdit) &&
        !Visible(dialog, kJumpKeyEdit) &&
        !Visible(dialog, kJumpPassphraseEdit) &&
        !Visible(dialog, kProxyHostEdit) &&
        GetText(dialog, kJumpPortEdit) == L"22" &&
        SendDlgItemMessageW(dialog, kJumpAuthCombo, CB_GETCURSEL, 0, 0) == 0 &&
        GetText(dialog, kChainHint) ==
            L"节点共 1 个（跳板 1，代理 0）";
    context->result.jump_labels =
        GetText(dialog, kJumpPortEdit) == L"22" &&
        GetText(dialog, kSubtitleText) == L"输入服务器、连接链与认证信息";
    HWND jump_password = GetDlgItem(dialog, kJumpPasswordEdit);
    context->result.jump_password_masked =
        jump_password != nullptr &&
        (GetWindowLongPtrW(jump_password, GWL_STYLE) & ES_PASSWORD) != 0 &&
        SendMessageW(jump_password, EM_GETPASSWORDCHAR, 0, 0) != 0;
    HWND host = GetDlgItem(dialog, kJumpHostEdit);
    HWND port = GetDlgItem(dialog, kJumpPortEdit);
    HWND user = GetDlgItem(dialog, kJumpUserEdit);
    HWND auth = GetDlgItem(dialog, kJumpAuthCombo);
    context->result.jump_tab_order =
        host != nullptr && port != nullptr && user != nullptr &&
        auth != nullptr &&
        GetNextDlgTabItem(dialog, host, FALSE) == port &&
        GetNextDlgTabItem(dialog, port, FALSE) == user &&
        GetNextDlgTabItem(dialog, user, FALSE) == auth &&
        GetNextDlgTabItem(dialog, auth, FALSE) == jump_password;
    SetText(dialog, kJumpHostEdit, L"jump.example.test");
    SetText(dialog, kJumpPortEdit, L"2222");
    SetText(dialog, kJumpUserEdit, L"jumper");
    SetText(dialog, kJumpPasswordEdit, L"jump-secret");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveJumpAuthSwitch(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"jump-auth.example.com", L"target-user",
                  L"target-secret");
    ClickButton(dialog, kAddJumpButton);
    SetText(dialog, kJumpPasswordEdit, L"switch-secret");
    SelectCombo(dialog, kJumpAuthCombo, 1);
    context->result.jump_auth_switch =
        !Visible(dialog, kJumpPasswordEdit) && Visible(dialog, kJumpKeyEdit) &&
        GetText(dialog, kJumpPasswordEdit).empty();
    SetText(dialog, kJumpKeyEdit, L"C:\\keys\\jump_switched");
    SetText(dialog, kJumpPassphraseEdit, L"switch-passphrase");
    SelectCombo(dialog, kJumpAuthCombo, 0);
    context->result.jump_auth_switch =
        context->result.jump_auth_switch &&
        Visible(dialog, kJumpPasswordEdit) &&
        !Visible(dialog, kJumpKeyEdit) &&
        GetText(dialog, kJumpPassphraseEdit).empty();
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveChainReorder(DriverContext* context, HWND dialog) {
    FillSshFields(dialog, L"chain.example.com", L"demo", L"secret");
    ClickButton(dialog, kAddProxyButton);
    SetText(dialog, kProxyHostEdit, L"p1.test");
    SetText(dialog, kProxyPortEdit, L"3128");
    ClickButton(dialog, kAddJumpButton);
    SetText(dialog, kJumpHostEdit, L"j1.test");
    SetText(dialog, kJumpPortEdit, L"2222");
    SetText(dialog, kJumpUserEdit, L"j1");
    SetText(dialog, kJumpPasswordEdit, L"j1-secret");
    ClickButton(dialog, kAddProxyButton);
    SetText(dialog, kProxyHostEdit, L"p2.test");
    SetText(dialog, kProxyPortEdit, L"1080");

    const bool inserted_after_selected =
        ListCount(dialog) == 3 && ListSelection(dialog) == 2 &&
        ListItemText(dialog, 0).find(L"p1.test") != std::wstring::npos &&
        ListItemText(dialog, 1).find(L"j1.test") != std::wstring::npos;
    SelectListItem(dialog, 1);
    const bool switch_loads_jump =
        Visible(dialog, kJumpHostEdit) &&
        GetText(dialog, kJumpHostEdit) == L"j1.test" &&
        GetText(dialog, kJumpUserEdit) == L"j1";
    ClickButton(dialog, kMoveDownButton);
    const bool moved_down =
        ListSelection(dialog) == 2 &&
        ListItemText(dialog, 0).find(L"p1.test") != std::wstring::npos &&
        ListItemText(dialog, 1).find(L"p2.test") != std::wstring::npos &&
        ListItemText(dialog, 2).find(L"j1.test") != std::wstring::npos &&
        GetText(dialog, kJumpHostEdit) == L"j1.test";
    ClickButton(dialog, kMoveUpButton);
    const bool moved_up =
        ListSelection(dialog) == 1 &&
        ListItemText(dialog, 1).find(L"j1.test") != std::wstring::npos &&
        ListItemText(dialog, 2).find(L"p2.test") != std::wstring::npos;
    SelectListItem(dialog, 0);
    const bool switch_loads_proxy =
        Visible(dialog, kProxyHostEdit) &&
        GetText(dialog, kProxyHostEdit) == L"p1.test";
    SelectListItem(dialog, 1);
    const bool jump_committed =
        GetText(dialog, kJumpHostEdit) == L"j1.test";
    context->result.chain_switch_commit =
        inserted_after_selected && switch_loads_jump && jump_committed &&
        switch_loads_proxy;
    ClickButton(dialog, kDeleteNodeButton);
    context->result.chain_reorder =
        moved_down && moved_up && ListCount(dialog) == 2 &&
        ListSelection(dialog) == 1 &&
        Visible(dialog, kProxyHostEdit) &&
        GetText(dialog, kProxyHostEdit) == L"p2.test";
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveChainLimit(DriverContext* context, HWND dialog) {
    const std::wstring hint = GetText(dialog, kChainHint);
    const bool full =
        ListCount(dialog) == 8 && hint == L"链路节点已达上限（8）" &&
        !IsEnabled(dialog, kAddProxyButton) &&
        !IsEnabled(dialog, kAddJumpButton) &&
        IsEnabled(dialog, kDeleteNodeButton) &&
        !IsEnabled(dialog, kMoveUpButton) &&
        IsEnabled(dialog, kMoveDownButton);
    ClickButton(dialog, kAddProxyButton);
    ClickButton(dialog, kAddJumpButton);
    const bool unchanged = ListCount(dialog) == 8;
    SelectListItem(dialog, 7);
    const bool last_bounds =
        !IsEnabled(dialog, kMoveDownButton) && IsEnabled(dialog, kMoveUpButton);
    context->result.chain_limit = full && unchanged && last_bounds;
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveChainProxyLimit(DriverContext* context, HWND dialog) {
    const bool at_limit =
        ListCount(dialog) == 4 &&
        GetText(dialog, kChainHint) ==
            L"代理已达上限（4），无法继续添加代理" &&
        !IsEnabled(dialog, kAddProxyButton) && IsEnabled(dialog, kAddJumpButton);
    ClickButton(dialog, kAddProxyButton);
    const bool blocked = ListCount(dialog) == 4;
    ClickButton(dialog, kAddJumpButton);
    const bool jump_added =
        ListCount(dialog) == 5 &&
        GetText(dialog, kChainHint) ==
            L"代理已达上限（4），无法继续添加代理" &&
        !IsEnabled(dialog, kAddProxyButton) && IsEnabled(dialog, kAddJumpButton);
    context->result.chain_limit_proxy_only = at_limit && blocked && jump_added;
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveChainErrorAutoSelect(DriverContext* context, HWND dialog) {
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    context->result.chain_error_select_second =
        !GetText(dialog, kErrorText).empty() &&
        FocusedControlIs(dialog, kJumpHostEdit) &&
        ListSelection(dialog) == 1 && Visible(dialog, kJumpHostEdit) &&
        !Visible(dialog, kProxyHostEdit);
    PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
}

void DriveTargetAuthSwitchKeepsChainSecrets(DriverContext* context,
                                            HWND dialog) {
    const bool loaded =
        Visible(dialog, kJumpPasswordEdit) &&
        GetText(dialog, kJumpPasswordEdit) == L"keep-jump-secret";
    SelectCombo(dialog, kAuthCombo, 1);
    const bool kept_in_editor =
        Visible(dialog, kJumpPasswordEdit) &&
        GetText(dialog, kJumpPasswordEdit) == L"keep-jump-secret";
    SetText(dialog, kKeyEdit, L"C:\\keys\\target_ed25519");
    context->result.chain_auth_keep = loaded && kept_in_editor;
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveChainPortGuard(DriverContext* context, HWND dialog) {
    const std::wstring proxy_error = L"代理端口必须是 1..65535 的整数";
    const std::wstring jump_error = L"跳板端口必须是 1..65535 的整数";
    const std::wstring proxy_item = L"1. 代理 · HTTP CONNECT · p1.test:3128";
    const std::wstring proxy_edited =
        L"1. 代理 · HTTP CONNECT · p1-edited.test:3128";
    const std::wstring jump_item = L"2. 跳板 · ju@j1.test:2222";
    const std::wstring jump_edited =
        L"2. 跳板 · ju@j1-edited.test:2222";

    // Proxy selected (index 0): an invalid port blocks add/move/select/OK
    // without rewriting the stored node or moving focus away from the port.
    SetText(dialog, kProxyHostEdit, L"p1-edited.test");
    SetText(dialog, kProxyPortEdit, L"0");
    ClickButton(dialog, kAddProxyButton);
    const bool proxy_add_blocked =
        ListCount(dialog) == 2 && ListSelection(dialog) == 0 &&
        GetText(dialog, kProxyHostEdit) == L"p1-edited.test" &&
        GetText(dialog, kProxyPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == proxy_error &&
        FocusedControlIs(dialog, kProxyPortEdit) &&
        ListItemText(dialog, 0) == proxy_item &&
        ListItemText(dialog, 1) == jump_item;

    ClickButton(dialog, kMoveDownButton);
    const bool proxy_move_blocked =
        ListCount(dialog) == 2 && ListSelection(dialog) == 0 &&
        ListItemText(dialog, 0) == proxy_item &&
        ListItemText(dialog, 1) == jump_item &&
        GetText(dialog, kProxyHostEdit) == L"p1-edited.test" &&
        GetText(dialog, kProxyPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == proxy_error &&
        FocusedControlIs(dialog, kProxyPortEdit);

    SelectListItem(dialog, 1);
    const bool proxy_select_blocked =
        ListSelection(dialog) == 0 && Visible(dialog, kProxyPortEdit) &&
        !Visible(dialog, kJumpPortEdit) &&
        GetText(dialog, kProxyHostEdit) == L"p1-edited.test" &&
        GetText(dialog, kProxyPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == proxy_error &&
        FocusedControlIs(dialog, kProxyPortEdit);

    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    const bool proxy_ok_blocked =
        IsWindow(dialog) != FALSE &&
        GetText(dialog, kErrorText) == proxy_error &&
        FocusedControlIs(dialog, kProxyPortEdit);
    context->result.chain_port_guard_proxy =
        proxy_add_blocked && proxy_move_blocked && proxy_select_blocked &&
        proxy_ok_blocked;

    // Correcting the port lets selection commit the edited node and switch.
    SetText(dialog, kProxyPortEdit, L"3128");
    SelectListItem(dialog, 1);
    const bool proxy_recovered =
        ListSelection(dialog) == 1 && Visible(dialog, kJumpPortEdit) &&
        !Visible(dialog, kProxyPortEdit) &&
        ListItemText(dialog, 0) == proxy_edited &&
        ListItemText(dialog, 1) == jump_item &&
        GetText(dialog, kJumpHostEdit) == L"j1.test" &&
        GetText(dialog, kJumpPortEdit) == L"2222";

    // Jump selected (index 1): an invalid port blocks add/move/select/OK too.
    SetText(dialog, kJumpHostEdit, L"j1-edited.test");
    SetText(dialog, kJumpPortEdit, L"0");
    ClickButton(dialog, kAddJumpButton);
    const bool jump_add_blocked =
        ListCount(dialog) == 2 && ListSelection(dialog) == 1 &&
        GetText(dialog, kJumpHostEdit) == L"j1-edited.test" &&
        GetText(dialog, kJumpPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == jump_error &&
        FocusedControlIs(dialog, kJumpPortEdit) &&
        ListItemText(dialog, 0) == proxy_edited &&
        ListItemText(dialog, 1) == jump_item;

    ClickButton(dialog, kMoveUpButton);
    const bool jump_move_blocked =
        ListCount(dialog) == 2 && ListSelection(dialog) == 1 &&
        ListItemText(dialog, 0) == proxy_edited &&
        ListItemText(dialog, 1) == jump_item &&
        GetText(dialog, kJumpHostEdit) == L"j1-edited.test" &&
        GetText(dialog, kJumpPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == jump_error &&
        FocusedControlIs(dialog, kJumpPortEdit);

    SelectListItem(dialog, 0);
    const bool jump_select_blocked =
        ListSelection(dialog) == 1 && Visible(dialog, kJumpPortEdit) &&
        !Visible(dialog, kProxyPortEdit) &&
        GetText(dialog, kJumpHostEdit) == L"j1-edited.test" &&
        GetText(dialog, kJumpPortEdit) == L"0" &&
        GetText(dialog, kErrorText) == jump_error &&
        FocusedControlIs(dialog, kJumpPortEdit);

    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(300);
    const bool jump_ok_blocked =
        IsWindow(dialog) != FALSE &&
        GetText(dialog, kErrorText) == jump_error &&
        FocusedControlIs(dialog, kJumpPortEdit);
    context->result.chain_port_guard_jump =
        proxy_recovered && jump_add_blocked && jump_move_blocked &&
        jump_select_blocked && jump_ok_blocked;

    // Correcting the jump port lets OK commit the edited node.
    SetText(dialog, kJumpPortEdit, L"2222");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveChainOomKeepsChain(DriverContext* context, HWND dialog) {
    // AUD-100: an OOM while formatting a validation error must leave the
    // configured chain intact even though the dialog stays open.
    SetText(dialog, kHostEdit, L"");
    sutty::FailNextConnectionDraftValidationMessageForTesting();
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
    Sleep(250);
    context->result.chain_oom_error =
        IsWindow(dialog) != FALSE &&
        GetText(dialog, kErrorText) == L"内存不足" &&
        SendDlgItemMessageW(dialog, kChainList, LB_GETCOUNT, 0, 0) == 1;
    SetText(dialog, kHostEdit, L"target.example.test");
    PostMessageW(dialog, WM_COMMAND, kOkButton, 0);
}

void DriveScenario(DriverContext* context) {
    int wait_ms = kDialogWaitMs;
    const std::wstring wait_override =
        ReadEnvironmentVariable(L"SUTTY_TEST_DIALOG_WAIT_MS");
    if (!wait_override.empty() &&
        !ParseDialogWaitMs(wait_override, &wait_ms)) {
        std::fwprintf(stderr,
                      L"connection_dialog driver_config_error scenario=%d exit=1\n",
                      context->scenario);
        std::fflush(stderr);
        ExitProcess(1);
    }
    HWND dialog = nullptr;
    if (!WaitForDialog(&dialog, wait_ms)) {
        std::fwprintf(stderr,
                      L"connection_dialog driver_timeout scenario=%d wait_ms=%d exit=1\n",
                      context->scenario, wait_ms);
        std::fflush(stderr);
        ExitProcess(1);
    }
    context->result.found = true;
    if (context->scenario == 0) {
        RECT dlu = {0, 0, 320, 200};
        MapDialogRect(dialog, &dlu);
        const DWORD base = GetDialogBaseUnits();
        context->result.template_units =
            (dlu.right - dlu.left) ==
                MulDiv(320, LOWORD(base), 4) &&
            (dlu.bottom - dlu.top) ==
                MulDiv(200, HIWORD(base), 8);
    }

    if (context->scenario == 0 || context->scenario == 10) {
        const auto sample_background = [dialog]() {
            HDC window_dc = GetDC(dialog);
            if (window_dc == nullptr) {
                return false;
            }
            HDC memory_dc = CreateCompatibleDC(window_dc);
            HBITMAP bitmap = CreateCompatibleBitmap(window_dc, 32, 32);
            ReleaseDC(dialog, window_dc);
            bool system_color = false;
            if (memory_dc != nullptr && bitmap != nullptr) {
                HGDIOBJ old_bitmap = SelectObject(memory_dc, bitmap);
                SendMessageW(dialog, WM_PRINTCLIENT,
                             reinterpret_cast<WPARAM>(memory_dc), PRF_CLIENT);
                system_color =
                    GetPixel(memory_dc, 5, 5) == GetSysColor(COLOR_3DFACE);
                SelectObject(memory_dc, old_bitmap);
            }
            if (bitmap != nullptr) {
                DeleteObject(bitmap);
            }
            if (memory_dc != nullptr) {
                DeleteDC(memory_dc);
            }
            return system_color;
        };
        const bool initial_background = sample_background();
        SendMessageW(dialog, WM_SYSCOLORCHANGE, 0, 0);
        context->result.background_system =
            initial_background && sample_background();
    }
    if (const std::wstring skip =
            ReadEnvironmentVariable(L"SUTTY_TEST_DIALOG_SKIP_DRIVE");
        skip == L"1" && context->scenario == 0) {
        return;
    }
    if (const std::wstring stuck =
            ReadEnvironmentVariable(L"SUTTY_TEST_DIALOG_DRIVER_STUCK");
        stuck == L"1" && context->scenario == 0) {
        Sleep(INFINITE);
    }
    switch (context->scenario) {
        case 0: DriveAccepted(context, dialog); break;
        case 1: PostMessageW(dialog, WM_COMMAND, kCancelButton, 0); break;
        case 2: DriveValidation(context, dialog); break;
        case 3: DrivePublicKey(context, dialog); break;
        case 4: DriveEnter(context, dialog); break;
        case 5: DriveEscape(context, dialog); break;
        case 6: DriveTab(context, dialog); break;
        case 7: DriveButtonFocus(context, dialog); break;
        case 8: DriveLayoutClamp(context, dialog); break;
        case 9: DriveScroll(context, dialog); break;
        case 10: DriveAddProxyAccepted(context, dialog); break;
        case 11: DriveAddProxyAuthAccepted(context, dialog); break;
        case 12: DriveProxyValidation(context, dialog); break;
        case 13: DrivePrefilledChain(context, dialog); break;
        case 14: {
            ClickButton(dialog, kAddProxyButton);
            SelectCombo(dialog, kProxyAuthCombo, 1);
            SetText(dialog, kProxyHostEdit, L"proxy.example.test");
            SetText(dialog, kProxyUsernameEdit, L"proxy-user");
            SetText(dialog, kProxyPasswordEdit, L"proxy-secret");
            ClickButton(dialog, kAddJumpButton);
            SetText(dialog, kJumpHostEdit, L"jump.example.test");
            SetText(dialog, kJumpUserEdit, L"jumper");
            SetText(dialog, kJumpPasswordEdit, L"jump-secret");
            PostMessageW(dialog, WM_COMMAND, kCancelButton, 0);
            break;
        }
        case 15: DriveAddJumpAccepted(context, dialog); break;
        case 16: DriveJumpAuthSwitch(context, dialog); break;
        case 17: DriveChainReorder(context, dialog); break;
        case 18: DriveChainLimit(context, dialog); break;
        case 19: DriveChainProxyLimit(context, dialog); break;
        case 20: DriveChainErrorAutoSelect(context, dialog); break;
        case 21: DriveTargetAuthSwitchKeepsChainSecrets(context, dialog); break;
        case 22: DriveFocusPassword(context, dialog); break;
        case 23: DriveFocusHostDefault(context, dialog); break;
        case 24: DriveInitialNoticeFallback(context, dialog); break;
        case 25: DriveChainPortGuard(context, dialog); break;
        case 26: DriveChainOomKeepsChain(context, dialog); break;
        default: PostMessageW(dialog, WM_COMMAND, kCancelButton, 0); break;
    }
}

ScenarioResult RunScenario(
    int scenario, sutty::ConnectionDraft* draft,
    sutty::ConnectionDialogOutcome* outcome,
    sutty::ConnectionDialogResult* result,
    const sutty::ConnectionDialogOptions& options = {}) {
    DriverContext context;
    context.scenario = scenario;
    const auto start = std::chrono::steady_clock::now();
    std::fwprintf(stderr, L"connection_dialog scenario=%d start\n", scenario);
    std::fflush(stderr);

    std::atomic<bool> dialog_finished{false};
    std::atomic<bool> watchdog_fired{false};
    std::thread driver(DriveScenario, &context);
    std::thread watchdog([&dialog_finished, &watchdog_fired, start, scenario] {
        bool fired = false;
        bool reported_close = false;
        std::chrono::steady_clock::time_point fired_at{};
        while (!dialog_finished.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            if (!fired &&
                now - start >= std::chrono::milliseconds(kScenarioWatchdogMs)) {
                fired = true;
                fired_at = now;
                watchdog_fired.store(true, std::memory_order_release);
                std::fwprintf(stderr,
                              L"connection_dialog watchdog scenario=%d action=close\n",
                              scenario);
                std::fflush(stderr);
            }
            if (fired) {
                const int posted = CloseDialogsForCurrentProcess();
                if (posted > 0 && !reported_close) {
                    reported_close = true;
                }
                if (now - fired_at >=
                    std::chrono::milliseconds(kWatchdogCloseAttemptsMs)) {
                    if (dialog_finished.load(std::memory_order_acquire)) {
                        break;
                    }
                    std::fwprintf(stderr,
                                  L"connection_dialog watchdog_force_exit scenario=%d exit=1\n",
                                  scenario);
                    std::fflush(stderr);
                    ExitProcess(1);
                }
            }
            Sleep(50);
        }
    });
    *result = sutty::ShowConnectionDialog(nullptr, draft, options);
    driver.join();
    dialog_finished.store(true, std::memory_order_release);
    watchdog.join();
    const bool watchdog_timeout = watchdog_fired.load(std::memory_order_acquire);
    *outcome = result->outcome;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    std::fwprintf(stderr,
                  L"connection_dialog scenario=%d end elapsed_ms=%lld outcome=%d\n",
                  scenario, static_cast<long long>(elapsed.count()),
                  static_cast<int>(result->outcome));
    if (watchdog_timeout) {
        std::fflush(stderr);
        ExitProcess(1);
    }
    std::fflush(stderr);
    return context.result;
}

sutty::ConnectionChainNode MakeProxyNode(const wchar_t* host,
                                         std::uint16_t port,
                                         bool socks,
                                         bool auth,
                                         const wchar_t* user,
                                         const wchar_t* password) {
    sutty::ConnectionChainNode node;
    node.kind = sutty::ConnectionChainNodeKind::kProxy;
    node.proxy.type = socks ? sutty::ssh::SshProxyType::kSocks5
                            : sutty::ssh::SshProxyType::kHttpConnect;
    node.proxy.host = host;
    node.proxy.port = port;
    node.proxy.auth_method =
        auth ? sutty::ssh::SshProxyAuthMethod::kUsernamePassword
             : sutty::ssh::SshProxyAuthMethod::kNone;
    if (auth) {
        node.proxy.username = user;
        node.proxy.password = password;
    }
    return node;
}

sutty::ConnectionChainNode MakeJumpNode(const wchar_t* host,
                                        std::uint16_t port,
                                        const wchar_t* user,
                                        const wchar_t* password) {
    sutty::ConnectionChainNode node;
    node.kind = sutty::ConnectionChainNodeKind::kJump;
    node.jump.endpoint.host = host;
    node.jump.endpoint.port = port;
    node.jump.endpoint.user = user;
    node.jump.auth.method = sutty::ssh::SshAuthMethod::kPassword;
    node.jump.auth.password = password;
    return node;
}

}  // namespace

int wmain() {
    bool accepted = false;
    bool accepted_fields = false;
    bool chain_initial_hidden = false;
    bool canceled = false;
    bool cancel_clears = false;
    bool cancel_chain_clears = false;
    bool validation = false;
    bool publickey = false;
    bool browse_hidden = false;
    bool password_masked = false;
    bool tab_order = false;
    bool tab_key = false;
    bool button_focus_ignored = false;
    bool enter_accepted = false;
    bool escape_canceled = false;
    bool layout_geometry = false;
    bool layout_clamped = false;
    bool auth_size_preserved = false;
    bool scroll_works = false;
    bool scroll_button_wheel = false;
    bool scroll_error_visible = false;
    bool scroll_footer_fixed = false;
    bool scroll_header_fixed = false;
    bool scroll_footer_position = false;
    bool background_system = false;
    bool proxy_add_reveal = false;
    bool proxy_default_port = false;
    bool proxy_auth_hidden = false;
    bool proxy_tab_order = false;
    bool proxy_auth_reveal = false;
    bool proxy_password_masked = false;
    bool proxy_auth_secret_clear = false;
    bool proxy_accept_fields = false;
    bool proxy_build = false;
    bool proxy_auth_fields = false;
    bool proxy_validation_host = false;
    bool proxy_validation_port = false;
    bool proxy_prefill_switch = false;
    bool chain_prefill_build = false;
    bool jump_add_reveal = false;
    bool jump_labels = false;
    bool jump_password_masked = false;
    bool jump_tab_order = false;
    bool jump_accept_fields = false;
    bool jump_build = false;
    bool jump_auth_switch = false;
    bool chain_switch_commit = false;
    bool chain_reorder = false;
    bool chain_reorder_build = false;
    bool chain_limit = false;
    bool chain_limit_proxy_only = false;
    bool chain_error_select_second = false;
    bool chain_auth_keep = false;
    bool chain_auth_keep_build = false;
    bool chain_port_guard_proxy = false;
    bool chain_port_guard_jump = false;
    bool chain_port_guard_build = false;
    bool template_units = false;
    bool chain_oom_preserved = false;
    bool password_focus_initial = false;
    bool host_focus_initial = false;
    bool focus_prefill = false;
    bool initial_notice_visible = false;
    bool notice_prefill = false;
    bool null_draft_failed = false;

    {
        RECT work = {0, 0, 1200, 700};
        RECT tall = {100, 500, 900, 1300};
        const RECT fitted =
            sutty::connection_dialog_internal::ClampDialogRectToWorkArea(
                tall, work);
        const bool height_capped = fitted.left == 100 && fitted.top == 0 &&
                                   fitted.right == 900 && fitted.bottom == 700;
        RECT below = {100, 600, 900, 1000};
        const RECT shifted =
            sutty::connection_dialog_internal::ClampDialogRectToWorkArea(
                below, work);
        const bool position_clamped = shifted.left == 100 &&
                                     shifted.top == 300 &&
                                     shifted.right == 900 &&
                                     shifted.bottom == 700;
        layout_geometry = height_capped && position_clamped;
    }
    {
        sutty::ConnectionDialogResult result =
            sutty::ShowConnectionDialog(nullptr, nullptr);
        null_draft_failed =
            result.outcome == sutty::ConnectionDialogOutcome::kFailed &&
            !result.error.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(0, &draft, &outcome, &result);
        accepted = driven.found &&
                   outcome == sutty::ConnectionDialogOutcome::kAccepted;
        accepted_fields = draft.host == L"example.com" && draft.port == 2222 &&
                          draft.user == L"demo" && draft.password == L"secret" &&
                          draft.chain.empty();
        chain_initial_hidden = driven.chain_initial_hidden;
        template_units = driven.template_units;
        password_masked = driven.password_masked;
        browse_hidden = driven.browse_hidden;
        tab_order = driven.tab_order;
        background_system = driven.background_system;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"must-clear";
        draft.password = L"must-clear";
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(1, &draft, &outcome, &result);
        canceled = driven.found &&
                   outcome == sutty::ConnectionDialogOutcome::kCanceled;
        cancel_clears = draft.host.empty() && draft.password.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(2, &draft, &outcome, &result);
        validation = driven.validation_error && driven.error_focus_host;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(3, &draft, &outcome, &result);
        publickey = driven.publickey_linkage &&
                    outcome == sutty::ConnectionDialogOutcome::kAccepted &&
                    draft.auth_method == sutty::ssh::SshAuthMethod::kPublicKey &&
                    draft.private_key_path == L"C:\\keys\\id_rsa" &&
                    draft.passphrase == L"phrase" && draft.password.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(4, &draft, &outcome, &result);
        enter_accepted =
            driven.enter_accepted &&
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.host == L"enter.example.com";
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(5, &draft, &outcome, &result);
        escape_canceled =
            driven.escape_canceled &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(6, &draft, &outcome, &result);
        tab_key = driven.tab_key &&
                  outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(7, &draft, &outcome, &result);
        button_focus_ignored =
            driven.button_focus_ignored &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(8, &draft, &outcome, &result);
        layout_clamped = driven.layout_clamped && driven.auth_size_preserved &&
                         outcome == sutty::ConnectionDialogOutcome::kCanceled;
        auth_size_preserved = driven.auth_size_preserved;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(9, &draft, &outcome, &result);
        scroll_works = driven.scroll_works &&
                       outcome == sutty::ConnectionDialogOutcome::kCanceled;
        scroll_footer_fixed = driven.scroll_footer_fixed;
        scroll_header_fixed = driven.scroll_header_fixed;
        scroll_footer_position = driven.scroll_footer_position;
        scroll_button_wheel = driven.scroll_button_wheel;
        scroll_error_visible = driven.scroll_error_visible;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(10, &draft, &outcome, &result);
        chain_initial_hidden = chain_initial_hidden && driven.chain_initial_hidden;
        proxy_add_reveal = driven.proxy_add_reveal;
        proxy_default_port = driven.proxy_default_port;
        proxy_auth_hidden = driven.proxy_auth_hidden;
        proxy_tab_order = driven.chain_tab_order;
        proxy_accept_fields =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 1 &&
            draft.chain[0].kind == sutty::ConnectionChainNodeKind::kProxy &&
            draft.chain[0].proxy.type == sutty::ssh::SshProxyType::kHttpConnect &&
            draft.chain[0].proxy.host == L"proxy.example.test" &&
            draft.chain[0].proxy.port == 3128 &&
            draft.chain[0].proxy.auth_method ==
                sutty::ssh::SshProxyAuthMethod::kNone &&
            draft.chain[0].proxy.username.empty() &&
            draft.chain[0].proxy.password.empty();
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(
            std::move(draft), &config, &build_error);
        proxy_build = built && config.jumps.empty() &&
                      config.endpoint.proxy_chain.proxies.size() == 1 &&
                      config.endpoint.proxy_chain.proxies[0].host ==
                          L"proxy.example.test" &&
                      config.endpoint.proxy_chain.proxies[0].port == 3128;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(11, &draft, &outcome, &result);
        proxy_default_port = proxy_default_port && driven.proxy_default_port;
        proxy_auth_reveal = driven.proxy_auth_reveal;
        proxy_password_masked = driven.proxy_password_masked;
        proxy_auth_secret_clear = driven.proxy_auth_secret_clear;
        proxy_auth_fields =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 1 &&
            draft.chain[0].proxy.type == sutty::ssh::SshProxyType::kSocks5 &&
            draft.chain[0].proxy.host == L"socks.example.test" &&
            draft.chain[0].proxy.port == 1080 &&
            draft.chain[0].proxy.auth_method ==
                sutty::ssh::SshProxyAuthMethod::kUsernamePassword &&
            draft.chain[0].proxy.username == L"proxy-user" &&
            draft.chain[0].proxy.password == L"proxy-secret";
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(12, &draft, &outcome, &result);
        proxy_validation_host = driven.proxy_validation_host;
        proxy_validation_port = driven.proxy_validation_port;
        proxy_tab_order = proxy_tab_order &&
                          outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"target.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"target-secret";
        draft.chain.push_back(MakeProxyNode(L"socks.example.test", 1080, true,
                                            true, L"proxy-user",
                                            L"proxy-secret"));
        sutty::ConnectionChainNode jump =
            MakeJumpNode(L"jump.example.test", 2222, L"jumper", L"");
        jump.jump.auth.method = sutty::ssh::SshAuthMethod::kPublicKey;
        jump.jump.auth.password.clear();
        jump.jump.auth.private_key_path = L"C:\\keys\\jump_ed25519";
        jump.jump.auth.public_key_path = L"C:\\keys\\jump_ed25519.pub";
        jump.jump.auth.passphrase = L"jump-key-passphrase";
        draft.chain.push_back(std::move(jump));
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(13, &draft, &outcome, &result);
        proxy_prefill_switch = driven.proxy_prefill_switch &&
                               driven.jump_add_reveal && driven.jump_labels;
        const bool fields_kept =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 2 &&
            draft.chain[0].proxy.host == L"socks.example.test" &&
            draft.chain[0].proxy.password == L"proxy-secret" &&
            draft.chain[1].jump.endpoint.host == L"jump.example.test" &&
            draft.chain[1].jump.auth.private_key_path ==
                L"C:\\keys\\jump_ed25519" &&
            draft.chain[1].jump.auth.passphrase == L"jump-key-passphrase";
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(std::move(draft),
                                                        &config, &build_error);
        chain_prefill_build =
            fields_kept && built && config.jumps.size() == 1 &&
            config.jumps[0].endpoint.proxy_chain.proxies.size() == 1 &&
            config.jumps[0].endpoint.proxy_chain.proxies[0].host ==
                L"socks.example.test" &&
            config.jumps[0].endpoint.proxy_chain.proxies[0].password ==
                L"proxy-secret" &&
            config.endpoint.proxy_chain.proxies.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(14, &draft, &outcome, &result);
        cancel_chain_clears =
            driven.found &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled &&
            draft.host.empty() && draft.chain.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(15, &draft, &outcome, &result);
        jump_add_reveal = driven.jump_add_reveal;
        jump_labels = driven.jump_labels;
        jump_password_masked = driven.jump_password_masked;
        jump_tab_order = driven.jump_tab_order;
        jump_accept_fields =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 1 &&
            draft.chain[0].kind == sutty::ConnectionChainNodeKind::kJump &&
            draft.chain[0].jump.endpoint.host == L"jump.example.test" &&
            draft.chain[0].jump.endpoint.port == 2222 &&
            draft.chain[0].jump.endpoint.user == L"jumper" &&
            draft.chain[0].jump.auth.method ==
                sutty::ssh::SshAuthMethod::kPassword &&
            draft.chain[0].jump.auth.password == L"jump-secret" &&
            draft.password == L"target-secret";
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(std::move(draft),
                                                        &config, &build_error);
        jump_build = built && config.jumps.size() == 1 &&
                     config.jumps[0].endpoint.host == L"jump.example.test" &&
                     config.jumps[0].endpoint.port == 2222 &&
                     config.jumps[0].auth.password == L"jump-secret" &&
                     config.endpoint.proxy_chain.proxies.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(16, &draft, &outcome, &result);
        jump_auth_switch = driven.jump_auth_switch &&
                           outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(17, &draft, &outcome, &result);
        chain_switch_commit = driven.chain_switch_commit;
        chain_reorder = driven.chain_reorder;
        const bool fields_kept =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 2 &&
            draft.chain[0].proxy.host == L"p1.test" &&
            draft.chain[0].proxy.port == 3128 &&
            draft.chain[1].proxy.host == L"p2.test" &&
            draft.chain[1].proxy.port == 1080;
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(std::move(draft),
                                                        &config, &build_error);
        chain_reorder_build =
            fields_kept && built && config.jumps.empty() &&
            config.endpoint.proxy_chain.proxies.size() == 2 &&
            config.endpoint.proxy_chain.proxies[0].host == L"p1.test" &&
            config.endpoint.proxy_chain.proxies[1].host == L"p2.test";
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"limit.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"secret";
        for (int i = 0; i < 4; ++i) {
            draft.chain.push_back(MakeJumpNode(L"jump.test", 22, L"u", L"p"));
        }
        for (int i = 0; i < 4; ++i) {
            draft.chain.push_back(
                MakeProxyNode(L"proxy.test", 8080, false, false, L"", L""));
        }
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(18, &draft, &outcome, &result);
        chain_limit = driven.chain_limit &&
                      outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"limit.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"secret";
        for (int i = 0; i < 4; ++i) {
            draft.chain.push_back(
                MakeProxyNode(L"proxy.test", 8080, false, false, L"", L""));
        }
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(19, &draft, &outcome, &result);
        chain_limit_proxy_only =
            driven.chain_limit_proxy_only &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"select.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"secret";
        draft.chain.push_back(
            MakeProxyNode(L"proxy.test", 8080, false, false, L"", L""));
        draft.chain.push_back(MakeJumpNode(L"", 22, L"jumper", L"secret"));
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(20, &draft, &outcome, &result);
        chain_error_select_second =
            driven.chain_error_select_second &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"keep.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"target-secret";
        draft.chain.push_back(
            MakeJumpNode(L"jump.example.test", 2222, L"jumper",
                         L"keep-jump-secret"));
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(21, &draft, &outcome, &result);
        const bool kept =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.auth_method == sutty::ssh::SshAuthMethod::kPublicKey &&
            draft.private_key_path == L"C:\\keys\\target_ed25519" &&
            draft.chain.size() == 1 &&
            draft.chain[0].jump.auth.password == L"keep-jump-secret";
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(std::move(draft),
                                                        &config, &build_error);
        chain_auth_keep = driven.chain_auth_keep;
        chain_auth_keep_build =
            kept && built && config.jumps.size() == 1 &&
            config.jumps[0].auth.password == L"keep-jump-secret";
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"prefill.example";
        draft.port = 50022;
        draft.user = L"jm";
        sutty::ConnectionDialogOptions options;
        options.focus_password = true;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven =
            RunScenario(22, &draft, &outcome, &result, options);
        password_focus_initial = driven.password_focus_initial;
        focus_prefill = driven.focus_prefill;
        password_focus_initial =
            password_focus_initial &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled &&
            draft.host.empty() && draft.user.empty();
    }
    {
        sutty::ConnectionDraft draft;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(23, &draft, &outcome, &result);
        host_focus_initial = driven.host_focus_initial &&
                             outcome == sutty::ConnectionDialogOutcome::kCanceled;
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"prefill.example";
        draft.port = 50022;
        draft.user = L"jm";
        draft.password = L"pipe-secret";
        sutty::ConnectionDialogOptions options;
        options.focus_password = true;
        options.initial_notice = kExpectedInitialNotice;
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven =
            RunScenario(24, &draft, &outcome, &result, options);
        initial_notice_visible = driven.initial_notice_visible;
        notice_prefill = driven.notice_prefill && driven.password_focus_initial;
        initial_notice_visible =
            initial_notice_visible &&
            outcome == sutty::ConnectionDialogOutcome::kCanceled &&
            draft.password.empty() && draft.host.empty();
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"guard.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"secret";
        draft.chain.push_back(
            MakeProxyNode(L"p1.test", 3128, false, false, L"", L""));
        draft.chain.push_back(
            MakeJumpNode(L"j1.test", 2222, L"ju", L"jp"));
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(25, &draft, &outcome, &result);
        chain_port_guard_proxy = driven.chain_port_guard_proxy;
        chain_port_guard_jump = driven.chain_port_guard_jump;
        const bool fields_kept =
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 2 &&
            draft.chain[0].kind == sutty::ConnectionChainNodeKind::kProxy &&
            draft.chain[0].proxy.host == L"p1-edited.test" &&
            draft.chain[0].proxy.port == 3128 &&
            draft.chain[1].kind == sutty::ConnectionChainNodeKind::kJump &&
            draft.chain[1].jump.endpoint.host == L"j1-edited.test" &&
            draft.chain[1].jump.endpoint.port == 2222 &&
            draft.chain[1].jump.endpoint.user == L"ju";
        sutty::ssh::SshSessionConfig config;
        sutty::ConnectionDraftError build_error;
        const bool built = sutty::BuildSshSessionConfig(std::move(draft),
                                                        &config, &build_error);
        chain_port_guard_build =
            fields_kept && built && config.jumps.size() == 1 &&
            config.jumps[0].endpoint.host == L"j1-edited.test" &&
            config.jumps[0].endpoint.port == 2222 &&
            config.jumps[0].endpoint.proxy_chain.proxies.size() == 1 &&
            config.jumps[0].endpoint.proxy_chain.proxies[0].host ==
                L"p1-edited.test" &&
            config.jumps[0].endpoint.proxy_chain.proxies[0].port == 3128 &&
            config.endpoint.proxy_chain.proxies.empty();
    }
    {
        sutty::ConnectionDraft draft;
        draft.host = L"target.example.test";
        draft.port = 22;
        draft.user = L"demo";
        draft.password = L"secret";
        draft.chain.push_back(MakeProxyNode(L"proxy.example.test", 3128,
                                            false, false, L"", L""));
        sutty::ConnectionDialogResult result;
        sutty::ConnectionDialogOutcome outcome =
            sutty::ConnectionDialogOutcome::kFailed;
        const ScenarioResult driven = RunScenario(26, &draft, &outcome, &result);
        chain_oom_preserved =
            driven.chain_oom_error &&
            outcome == sutty::ConnectionDialogOutcome::kAccepted &&
            draft.chain.size() == 1 &&
            draft.chain[0].kind == sutty::ConnectionChainNodeKind::kProxy &&
            draft.chain[0].proxy.host == L"proxy.example.test" &&
            draft.chain[0].proxy.port == 3128;
    }

    const bool ok =
        accepted && accepted_fields && chain_initial_hidden && canceled &&
        cancel_clears && cancel_chain_clears && background_system &&
        validation && publickey && browse_hidden && password_masked &&
        tab_order && enter_accepted && escape_canceled && tab_key &&
        button_focus_ignored && layout_geometry && layout_clamped &&
        auth_size_preserved && scroll_works && scroll_footer_fixed &&
        scroll_header_fixed && scroll_footer_position && scroll_button_wheel &&
        scroll_error_visible && proxy_add_reveal && proxy_default_port &&
        proxy_auth_hidden && proxy_tab_order && proxy_auth_reveal &&
        proxy_password_masked && proxy_auth_secret_clear &&
        proxy_accept_fields && proxy_build && proxy_auth_fields &&
        proxy_validation_host && proxy_validation_port &&
        proxy_prefill_switch && chain_prefill_build && jump_add_reveal &&
        jump_labels && jump_password_masked && jump_tab_order &&
        jump_accept_fields && jump_build && jump_auth_switch &&
        chain_switch_commit && chain_reorder && chain_reorder_build &&
        chain_limit && chain_limit_proxy_only &&
        chain_error_select_second && chain_auth_keep &&
        chain_auth_keep_build && chain_port_guard_proxy &&
        chain_port_guard_jump && chain_port_guard_build &&
        template_units && chain_oom_preserved &&
        password_focus_initial &&
        host_focus_initial && focus_prefill && initial_notice_visible &&
        notice_prefill && null_draft_failed;
    std::wprintf(
        L"connection_dialog accepted=%d fields=%d chainhidden=%d cancel=%d "
        L"clears=%d chaincancel=%d background=%d validation=%d publickey=%d "
        L"browsehidden=%d masking=%d tab=%d tabkey=%d enter=%d esc=%d "
        L"buttonfocus=%d layoutgeom=%d layout=%d authsize=%d scroll=%d "
        L"buttonwheel=%d footer=%d header=%d footerpos=%d error=%d "
        L"proxyadd=%d proxyport=%d proxyauthhide=%d proxytab=%d "
        L"proxyauth=%d proxymask=%d proxyauthclear=%d proxyfields=%d "
        L"proxybuild=%d proxyauthfields=%d proxyvalidatehost=%d "
        L"proxyvalidateport=%d proxyprefill=%d chainprefillbuild=%d "
        L"jumpadd=%d jumplabels=%d jumpmask=%d jumptab=%d jumpfields=%d "
        L"jumpbuild=%d jumpauthswitch=%d chaincommit=%d chainreorder=%d "
        L"chainreorderbuild=%d chainlimit=%d chainlimitproxy=%d "
        L"chainerrorselect=%d chainauthkeep=%d chainauthkeepbuild=%d "
        L"chainportguardproxy=%d chainportguardjump=%d "
        L"chainportguardbuild=%d units=%d chainoom=%d "
        L"pwfocus=%d hostfocus=%d focusfill=%d notice=%d noticefill=%d "
        L"null=%d exit=%d\n",
        accepted ? 1 : 0, accepted_fields ? 1 : 0, chain_initial_hidden ? 1 : 0,
        canceled ? 1 : 0, cancel_clears ? 1 : 0, cancel_chain_clears ? 1 : 0,
        background_system ? 1 : 0, validation ? 1 : 0, publickey ? 1 : 0,
        browse_hidden ? 1 : 0, password_masked ? 1 : 0, tab_order ? 1 : 0,
        tab_key ? 1 : 0, enter_accepted ? 1 : 0, escape_canceled ? 1 : 0,
        button_focus_ignored ? 1 : 0, layout_geometry ? 1 : 0,
        layout_clamped ? 1 : 0, auth_size_preserved ? 1 : 0,
        scroll_works ? 1 : 0, scroll_button_wheel ? 1 : 0,
        scroll_footer_fixed ? 1 : 0, scroll_header_fixed ? 1 : 0,
        scroll_footer_position ? 1 : 0, scroll_error_visible ? 1 : 0,
        proxy_add_reveal ? 1 : 0, proxy_default_port ? 1 : 0,
        proxy_auth_hidden ? 1 : 0, proxy_tab_order ? 1 : 0,
        proxy_auth_reveal ? 1 : 0, proxy_password_masked ? 1 : 0,
        proxy_auth_secret_clear ? 1 : 0, proxy_accept_fields ? 1 : 0,
        proxy_build ? 1 : 0, proxy_auth_fields ? 1 : 0,
        proxy_validation_host ? 1 : 0, proxy_validation_port ? 1 : 0,
        proxy_prefill_switch ? 1 : 0, chain_prefill_build ? 1 : 0,
        jump_add_reveal ? 1 : 0, jump_labels ? 1 : 0,
        jump_password_masked ? 1 : 0, jump_tab_order ? 1 : 0,
        jump_accept_fields ? 1 : 0, jump_build ? 1 : 0,
        jump_auth_switch ? 1 : 0, chain_switch_commit ? 1 : 0,
        chain_reorder ? 1 : 0, chain_reorder_build ? 1 : 0,
        chain_limit ? 1 : 0, chain_limit_proxy_only ? 1 : 0,
        chain_error_select_second ? 1 : 0, chain_auth_keep ? 1 : 0,
        chain_auth_keep_build ? 1 : 0, chain_port_guard_proxy ? 1 : 0,
        chain_port_guard_jump ? 1 : 0, chain_port_guard_build ? 1 : 0,
        template_units ? 1 : 0, chain_oom_preserved ? 1 : 0,
        password_focus_initial ? 1 : 0,
        host_focus_initial ? 1 : 0, focus_prefill ? 1 : 0,
        initial_notice_visible ? 1 : 0, notice_prefill ? 1 : 0,
        null_draft_failed ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}