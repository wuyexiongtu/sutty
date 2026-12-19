#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_win32.h"
#include "putty_session_registry.h"
#include "startup.h"

namespace {

constexpr wchar_t kDialogTitle[] = L"新建连接 - sutty";
constexpr wchar_t kMainWindowClass[] = L"SuttyMainWindow";
constexpr wchar_t kExpectedPpkNotice[] =
    L"不支持 PuTTY .ppk 私钥，请改用 OpenSSH/PEM 私钥或密码";
constexpr wchar_t kExpectedIgnoredPasswordNotice[] =
    L"已忽略传入密码；请手动输入，并在 WinSCP 中关闭“传递密码到 PuTTY”";
constexpr wchar_t kExpectedPpkAndIgnoredPasswordNotice[] =
    L"已忽略传入密码，且不支持 PuTTY .ppk 私钥；请在 WinSCP 中关闭“传递密码到 PuTTY”";

// Mirror the private Win32 template ids in connection_dialog.cpp. These are
// automation addresses, not a public contract.
constexpr int kHostEdit = 1002;
constexpr int kPortEdit = 1004;
constexpr int kUserEdit = 1006;
constexpr int kAuthCombo = 1008;
constexpr int kPasswordEdit = 1010;
constexpr int kKeyEdit = 1012;
constexpr int kErrorText = 1015;

constexpr int kDialogWaitMs = 10000;

int g_failures = 0;

void Check(bool condition, const char* label) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL %s\n", label);
    }
}

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

int g_clipboard_calls = 0;

std::unique_ptr<sutty::Clipboard> CountingClipboard() {
    ++g_clipboard_calls;
    return std::make_unique<sutty::Win32Clipboard>();
}

struct ReportCapture {
    std::wstring message;
    int calls = 0;
};

void CaptureReport(void* context, const wchar_t* message) {
    auto* capture = static_cast<ReportCapture*>(context);
    ++capture->calls;
    capture->message = message == nullptr ? L"" : message;
}

std::string Utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int bytes = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(),
                        static_cast<int>(text.size()), out.data(), bytes,
                        nullptr, nullptr);
    return out;
}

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

HWND FindMainWindowForCurrentProcess() {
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
                std::wcscmp(class_name, kMainWindowClass) != 0) {
                return TRUE;
            }
            state->found = window;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&context));
    return context.found;
}

std::wstring GetControlText(HWND dialog, int id) {
    wchar_t buffer[1024] = {};
    GetDlgItemTextW(dialog, id, buffer, static_cast<int>(std::size(buffer)));
    return std::wstring(buffer);
}

bool FocusedControlIs(HWND dialog, int control_id) {
    const DWORD thread_id = GetWindowThreadProcessId(dialog, nullptr);
    GUITHREADINFO info = {};
    info.cbSize = sizeof(info);
    return thread_id != 0 && GetGUIThreadInfo(thread_id, &info) != FALSE &&
           info.hwndFocus == GetDlgItem(dialog, control_id);
}

bool WaitForFocus(HWND dialog, int control_id) {
    for (int elapsed = 0; elapsed < 1000; elapsed += 10) {
        if (FocusedControlIs(dialog, control_id)) {
            return true;
        }
        Sleep(10);
    }
    return FocusedControlIs(dialog, control_id);
}

struct DriverSpec {
    std::wstring host;
    std::wstring port;
    std::wstring user;
    int auth_index = 0;
    std::wstring password;
    std::wstring key_path;
    std::wstring notice;
    int focus_id = kHostEdit;
};

struct DriverReport {
    bool dialog_seen = false;
    bool main_seen = false;
    bool fields_ok = false;
    bool auth_ok = false;
    bool password_ok = false;
    bool key_ok = false;
    bool notice_ok = false;
    bool focus_ok = false;
    bool handled = false;
    bool timed_out = false;
    bool app_finished_early = false;
};

void InspectAndCancelDialog(HWND dialog, const DriverSpec& spec,
                            DriverReport* report) {
    report->fields_ok =
        GetControlText(dialog, kHostEdit) == spec.host &&
        GetControlText(dialog, kPortEdit) == spec.port &&
        GetControlText(dialog, kUserEdit) == spec.user;
    report->auth_ok =
        static_cast<int>(SendDlgItemMessageW(dialog, kAuthCombo, CB_GETCURSEL,
                                            0, 0)) == spec.auth_index;
    report->password_ok =
        GetControlText(dialog, kPasswordEdit) == spec.password;
    report->key_ok = GetControlText(dialog, kKeyEdit) == spec.key_path;
    report->notice_ok = GetControlText(dialog, kErrorText) == spec.notice;
    report->focus_ok = WaitForFocus(dialog, spec.focus_id);
    PostMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
    report->handled = true;
}

void DriveScenario(const DriverSpec* spec, DriverReport* report,
                   const std::atomic<bool>* app_finished) {
    const auto start = std::chrono::steady_clock::now();

    while (std::chrono::steady_clock::now() - start <
           std::chrono::milliseconds(kDialogWaitMs)) {
        if (app_finished->load(std::memory_order_acquire)) {
            report->app_finished_early = true;
            return;
        }
        if (FindMainWindowForCurrentProcess() != nullptr) {
            report->main_seen = true;
        }
        HWND dialog = FindDialogForCurrentProcess();
        if (dialog != nullptr) {
            report->dialog_seen = true;
            InspectAndCancelDialog(dialog, *spec, report);
            return;
        }
        Sleep(20);
    }
    report->timed_out = true;
    HWND dialog = FindDialogForCurrentProcess();
    if (dialog != nullptr) {
        report->dialog_seen = true;
        PostMessageW(dialog, WM_CLOSE, 0, 0);
    }
    HWND main = FindMainWindowForCurrentProcess();
    if (main != nullptr) {
        report->main_seen = true;
        PostMessageW(main, WM_CLOSE, 0, 0);
    }
}

struct CaseOutcome {
    int exit_code = -1;
    int clipboard_calls = 0;
    int report_calls = 0;
    std::wstring report_message;
    DriverReport driver;
    bool no_leftover_windows = false;
};

void DumpOutcome(const wchar_t* label, const CaseOutcome& outcome) {
    const std::string label_utf8 = Utf8(label);
    const std::string report_utf8 = Utf8(outcome.report_message);
    std::fprintf(
        stderr,
        "%s exit=%d clipboard=%d report_calls=%d report=%s "
        "dialog=%d main=%d handled=%d timeout=%d early=%d fields=%d auth=%d "
        "password=%d key=%d notice=%d focus=%d leftover=%d\n",
        label_utf8.c_str(), outcome.exit_code, outcome.clipboard_calls,
        outcome.report_calls, report_utf8.c_str(),
        outcome.driver.dialog_seen ? 1 : 0,
        outcome.driver.main_seen ? 1 : 0,
        outcome.driver.handled ? 1 : 0,
        outcome.driver.timed_out ? 1 : 0,
        outcome.driver.app_finished_early ? 1 : 0,
        outcome.driver.fields_ok ? 1 : 0,
        outcome.driver.auth_ok ? 1 : 0,
        outcome.driver.password_ok ? 1 : 0,
        outcome.driver.key_ok ? 1 : 0,
        outcome.driver.notice_ok ? 1 : 0,
        outcome.driver.focus_ok ? 1 : 0,
        outcome.no_leftover_windows ? 1 : 0);
    std::fflush(stderr);
}

void DrainThreadMessageQueue() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message != WM_QUIT) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

CaseOutcome RunUiCase(const std::wstring& command_line,
                      const DriverSpec& spec) {
    // A prior dialog-cancel startup destroys its window without entering the
    // message loop; WM_DESTROY posts WM_QUIT, which must not leak into the
    // next in-process RunApplication invocation.
    DrainThreadMessageQueue();
    CaseOutcome outcome;
    std::atomic<bool> app_finished{false};
    std::thread driver(DriveScenario, &spec, &outcome.driver, &app_finished);

    g_clipboard_calls = 0;
    ReportCapture capture;
    outcome.exit_code = sutty::RunApplication(
        GetModuleHandleW(nullptr), SW_HIDE, &CountingClipboard,
        {&CaptureReport, &capture}, command_line.c_str());
    app_finished.store(true, std::memory_order_release);
    driver.join();

    outcome.clipboard_calls = g_clipboard_calls;
    outcome.report_calls = capture.calls;
    outcome.report_message = capture.message;
    outcome.no_leftover_windows =
        FindMainWindowForCurrentProcess() == nullptr &&
        FindDialogForCurrentProcess() == nullptr;
    return outcome;
}

bool KeyExists(const wchar_t* path) {
    HKEY key = nullptr;
    const LONG status =
        RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key);
    if (key != nullptr) {
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

bool WriteRegString(HKEY key, const wchar_t* name,
                    const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    return RegSetValueExW(key, name, 0, REG_SZ,
                          reinterpret_cast<const BYTE*>(value.c_str()),
                          bytes) == ERROR_SUCCESS;
}

bool WriteRegDword(HKEY key, const wchar_t* name, DWORD value) {
    return RegSetValueExW(key, name, 0, REG_DWORD,
                          reinterpret_cast<const BYTE*>(&value),
                          sizeof(value)) == ERROR_SUCCESS;
}

// Creates uniquely named real PuTTY session keys under the stock HKCU path
// used by ReadPuttySession and removes only what this test created.
class PuttySessionsFixture {
  public:
    PuttySessionsFixture()
        : sessions_existed_(
              KeyExists(sutty::kPuttySessionsRegistryPath)),
          putty_existed_(KeyExists(L"Software\\SimonTatham\\PuTTY")),
          simon_existed_(KeyExists(L"Software\\SimonTatham")) {}

    ~PuttySessionsFixture() { Cleanup(); }

    bool AddSession(const std::wstring& name, const std::wstring& host,
                    DWORD port, const std::wstring& user,
                    const wchar_t* public_key_file) {
        std::wstring encoded;
        if (!sutty::EncodePuttySessionKey(name, &encoded) || encoded.empty()) {
            return false;
        }
        const std::wstring path =
            std::wstring(sutty::kPuttySessionsRegistryPath) + L"\\" + encoded;
        HKEY key = nullptr;
        const LONG status =
            RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
                            KEY_ALL_ACCESS, nullptr, &key, nullptr);
        if (status != ERROR_SUCCESS || key == nullptr) {
            return false;
        }
        bool ok = WriteRegString(key, L"HostName", host) &&
                  WriteRegDword(key, L"PortNumber", port) &&
                  WriteRegString(key, L"UserName", user);
        if (ok && public_key_file != nullptr) {
            ok = WriteRegString(key, L"PublicKeyFile", public_key_file);
        }
        RegCloseKey(key);
        if (!ok) {
            RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
            return false;
        }
        created_paths_.push_back(path);
        return true;
    }

    void Cleanup() {
        for (const std::wstring& path : created_paths_) {
            RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
        }
        created_paths_.clear();
        if (!sessions_existed_) {
            RegDeleteKeyW(HKEY_CURRENT_USER,
                          sutty::kPuttySessionsRegistryPath);
        }
        if (!putty_existed_) {
            RegDeleteKeyW(HKEY_CURRENT_USER,
                          L"Software\\SimonTatham\\PuTTY");
        }
        if (!simon_existed_) {
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\SimonTatham");
        }
    }

  private:
    bool sessions_existed_ = false;
    bool putty_existed_ = false;
    bool simon_existed_ = false;
    std::vector<std::wstring> created_paths_;
};

std::wstring MakeSessionName(const wchar_t* label) {
    return L"Sutty Startup UI " + std::to_wstring(GetCurrentProcessId()) +
           L" " + std::to_wstring(GetTickCount64()) + L" " + label;
}

std::wstring LoadCommand(const std::wstring& session) {
    return L"\"sutty.exe\" -load \"" + session + L"\"";
}

}  // namespace

int main() {
    PuttySessionsFixture fixture;

    // Case 1: password session opens the pre-filled dialog with focus on the
    // password field; Cancel exits normally without leaving an empty tab or
    // window.
    {
        const std::wstring session = MakeSessionName(L"password");
        Check(fixture.AddSession(session, L"pw.example", 2222, L"demo", nullptr),
              "registry_add_password");
        DriverSpec spec;
        spec.host = L"pw.example";
        spec.port = L"2222";
        spec.user = L"demo";
        spec.auth_index = 0;
        spec.password.clear();
        spec.key_path.clear();
        spec.notice.clear();
        spec.focus_id = kPasswordEdit;
        const CaseOutcome outcome = RunUiCase(LoadCommand(session), spec);
        DumpOutcome(L"password", outcome);
        Check(outcome.exit_code == 0, "password_cancel_exit0");
        Check(outcome.clipboard_calls == 1, "password_cancel_clipboard");
        Check(outcome.report_calls == 0, "password_cancel_no_report");
        Check(outcome.driver.dialog_seen, "password_cancel_dialog");
        Check(outcome.driver.main_seen, "password_cancel_main");
        Check(outcome.driver.fields_ok, "password_cancel_fields");
        Check(outcome.driver.auth_ok, "password_cancel_auth");
        Check(outcome.driver.password_ok, "password_cancel_password_empty");
        Check(outcome.driver.key_ok, "password_cancel_no_key");
        Check(outcome.driver.notice_ok, "password_cancel_no_notice");
        Check(outcome.driver.focus_ok, "password_cancel_focus");
        Check(outcome.driver.handled && !outcome.driver.timed_out,
              "password_cancel_handled");
        Check(outcome.no_leftover_windows, "password_cancel_no_leftover");
    }

    // Case 2: PuTTY .ppk key falls back to the password dialog with a visible
    // notice and no key path pre-filled; Cancel exits normally.
    {
        const std::wstring session = MakeSessionName(L"ppk");
        Check(fixture.AddSession(session, L"ppk.example", 2222, L"demo",
                                 L"C:\\keys\\id_ed25519.ppk"),
              "registry_add_ppk");
        DriverSpec spec;
        spec.host = L"ppk.example";
        spec.port = L"2222";
        spec.user = L"demo";
        spec.auth_index = 0;
        spec.password.clear();
        spec.key_path.clear();
        spec.notice = kExpectedPpkNotice;
        spec.focus_id = kPasswordEdit;
        const CaseOutcome outcome = RunUiCase(LoadCommand(session), spec);
        DumpOutcome(L"ppk", outcome);
        Check(outcome.exit_code == 0, "ppk_cancel_exit0");
        Check(outcome.driver.dialog_seen && outcome.driver.main_seen,
              "ppk_cancel_windows");
        Check(outcome.driver.fields_ok, "ppk_cancel_fields");
        Check(outcome.driver.auth_ok, "ppk_cancel_password_auth");
        Check(outcome.driver.password_ok, "ppk_cancel_password_empty");
        Check(outcome.driver.key_ok, "ppk_cancel_key_empty");
        Check(outcome.driver.notice_ok, "ppk_cancel_notice");
        Check(outcome.driver.focus_ok, "ppk_cancel_focus");
        Check(outcome.driver.handled && !outcome.driver.timed_out,
              "ppk_cancel_handled");
        Check(outcome.no_leftover_windows, "ppk_cancel_no_leftover");
    }

    // Case 2b: a .ppk session combined with ignored password transport shows
    // the combined non-fatal notice and still falls back to password auth.
    {
        const std::wstring session = MakeSessionName(L"ppk_ignored");
        Check(fixture.AddSession(session, L"ppk.example", 2222, L"demo",
                                 L"C:\\keys\\id_ed25519.ppk"),
              "registry_add_ppk_ignored");
        DriverSpec spec;
        spec.host = L"ppk.example";
        spec.port = L"2222";
        spec.user = L"demo";
        spec.auth_index = 0;
        spec.password.clear();
        spec.key_path.clear();
        spec.notice = kExpectedPpkAndIgnoredPasswordNotice;
        spec.focus_id = kPasswordEdit;
        const std::wstring command =
            LoadCommand(session) + L" -pwfile \"\\\\.\\pipe\\sutty_fake\"";
        const CaseOutcome outcome = RunUiCase(command, spec);
        DumpOutcome(L"ppk_ignored", outcome);
        Check(outcome.exit_code == 0, "ppk_ignored_cancel_exit0");
        Check(outcome.clipboard_calls == 1, "ppk_ignored_clipboard");
        Check(outcome.report_calls == 0, "ppk_ignored_no_report");
        Check(outcome.driver.dialog_seen && outcome.driver.main_seen,
              "ppk_ignored_windows");
        Check(outcome.driver.fields_ok, "ppk_ignored_fields");
        Check(outcome.driver.auth_ok, "ppk_ignored_auth");
        Check(outcome.driver.password_ok, "ppk_ignored_password_empty");
        Check(outcome.driver.key_ok, "ppk_ignored_key_empty");
        Check(outcome.driver.notice_ok, "ppk_ignored_notice");
        Check(outcome.driver.focus_ok, "ppk_ignored_focus");
        Check(outcome.driver.handled && !outcome.driver.timed_out,
              "ppk_ignored_handled");
        Check(outcome.no_leftover_windows, "ppk_ignored_no_leftover");
    }

    // Case 3: -pw/-pwfile (WinSCP's password transports) are ignored; sutty
    // still opens the pre-filled dialog with an empty password field, focused
    // password input, and a non-fatal notice telling the user to disable
    // "传递密码到 PuTTY" in WinSCP.
    {
        const std::wstring session = MakeSessionName(L"pwignored");
        Check(fixture.AddSession(session, L"pwignored.example", 2222, L"demo",
                                 nullptr),
              "registry_add_pwignored");
        DriverSpec spec;
        spec.host = L"pwignored.example";
        spec.port = L"2222";
        spec.user = L"demo";
        spec.auth_index = 0;
        spec.password.clear();
        spec.key_path.clear();
        spec.notice = kExpectedIgnoredPasswordNotice;
        spec.focus_id = kPasswordEdit;
        const std::wstring command =
            LoadCommand(session) +
            L" -pw \"S3cr3t!\" -pwfile \"\\\\.\\pipe\\sutty_fake\"";
        const CaseOutcome outcome = RunUiCase(command, spec);
        DumpOutcome(L"pwignored", outcome);
        Check(outcome.exit_code == 0, "pwignored_cancel_exit0");
        Check(outcome.clipboard_calls == 1, "pwignored_clipboard");
        Check(outcome.report_calls == 0, "pwignored_no_report");
        Check(outcome.driver.dialog_seen && outcome.driver.main_seen,
              "pwignored_windows");
        Check(outcome.driver.fields_ok, "pwignored_fields");
        Check(outcome.driver.auth_ok, "pwignored_auth");
        Check(outcome.driver.password_ok, "pwignored_password_empty");
        Check(outcome.driver.key_ok, "pwignored_key_empty");
        Check(outcome.driver.notice_ok, "pwignored_notice");
        Check(outcome.driver.focus_ok, "pwignored_focus");
        Check(outcome.driver.handled && !outcome.driver.timed_out,
              "pwignored_handled");
        Check(outcome.no_leftover_windows, "pwignored_no_leftover");
    }

    // Case 3b: password argument without -load still opens the default dialog
    // with the same non-fatal notice.
    {
        DriverSpec spec;
        spec.host.clear();
        spec.port = L"22";
        spec.user.clear();
        spec.auth_index = 0;
        spec.password.clear();
        spec.key_path.clear();
        spec.notice = kExpectedIgnoredPasswordNotice;
        spec.focus_id = kHostEdit;
        const CaseOutcome outcome =
            RunUiCase(L"\"sutty.exe\" -pw \"S3cr3t!\"", spec);
        DumpOutcome(L"pwignored_default", outcome);
        Check(outcome.exit_code == 0, "pwignored_default_exit0");
        Check(outcome.clipboard_calls == 1, "pwignored_default_clipboard");
        Check(outcome.report_calls == 0, "pwignored_default_no_report");
        Check(outcome.driver.dialog_seen && outcome.driver.main_seen,
              "pwignored_default_windows");
        Check(outcome.driver.fields_ok, "pwignored_default_fields");
        Check(outcome.driver.auth_ok, "pwignored_default_auth");
        Check(outcome.driver.password_ok, "pwignored_default_password_empty");
        Check(outcome.driver.key_ok, "pwignored_default_key_empty");
        Check(outcome.driver.notice_ok, "pwignored_default_notice");
        Check(outcome.driver.focus_ok, "pwignored_default_focus");
        Check(outcome.driver.handled && !outcome.driver.timed_out,
              "pwignored_default_handled");
        Check(outcome.no_leftover_windows, "pwignored_default_no_leftover");
    }

    // Case 4: supported OpenSSH/PEM key pre-fills public-key authentication and
    // the key path in the dialog; focus stays on the host field.
    {
        const std::wstring session = MakeSessionName(L"pubkey");
        Check(fixture.AddSession(session, L"key.example", 2222, L"demo",
                                 L"C:\\keys\\id_ed25519"),
              "registry_add_pubkey");
        DriverSpec spec;
        spec.host = L"key.example";
        spec.port = L"2222";
        spec.user = L"demo";
        spec.auth_index = 1;
        spec.password.clear();
        spec.key_path = L"C:\\keys\\id_ed25519";
        spec.notice.clear();
        spec.focus_id = kHostEdit;
        const CaseOutcome outcome = RunUiCase(LoadCommand(session), spec);
        DumpOutcome(L"pubkey", outcome);
        Check(outcome.exit_code == 0, "pubkey_cancel_exit0");
        Check(outcome.driver.dialog_seen && outcome.driver.main_seen,
              "pubkey_cancel_windows");
        Check(outcome.driver.fields_ok, "pubkey_cancel_fields");
        Check(outcome.driver.auth_ok, "pubkey_cancel_auth");
        Check(outcome.driver.password_ok, "pubkey_cancel_password_empty");
        Check(outcome.driver.key_ok, "pubkey_cancel_key_prefill");
        Check(outcome.driver.notice_ok, "pubkey_cancel_no_notice");
        Check(outcome.driver.focus_ok, "pubkey_cancel_focus");
        Check(outcome.no_leftover_windows, "pubkey_cancel_no_leftover");
    }

    // Case 5: registry/session failure leaves no window and no clipboard work.
    {
        const std::wstring missing = MakeSessionName(L"missing");
        ReportCapture capture;
        g_clipboard_calls = 0;
        const std::wstring command = LoadCommand(missing);
        const int exit_code = sutty::RunApplication(
            GetModuleHandleW(nullptr), SW_HIDE, &CountingClipboard,
            {&CaptureReport, &capture}, command.c_str());
        Check(exit_code == sutty::kExitLaunchFailure, "missing_session_exit4");
        Check(capture.calls == 1 &&
                  Contains(capture.message, L"找不到 PuTTY 会话"),
              "missing_session_message");
        Check(g_clipboard_calls == 0, "missing_session_no_clipboard");
        Check(FindMainWindowForCurrentProcess() == nullptr,
              "missing_session_no_window");
    }

    const bool ok = g_failures == 0;
    std::printf(
        "startup_putty_ui password=1 ppk=1 pwignored=1 default_ignore=1 "
        "ppk_ignore=1 pubkey=1 missing=1 failures=%d exit=%d\n",
        g_failures, ok ? 0 : 1);
    return ok ? 0 : 1;
}