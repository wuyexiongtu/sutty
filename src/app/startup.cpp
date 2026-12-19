#include "startup.h"

#include <shellapi.h>

#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app_window.h"
#include "connection_draft.h"
#include "crash_handler.h"
#include "launch_options.h"
#include "putty_launch.h"
#include "putty_session_registry.h"

namespace sutty {
namespace {

void ReportStartupError(const StartupErrorReporter& reporter,
                        const wchar_t* message) noexcept {
    if (reporter.report == nullptr || message == nullptr) {
        return;
    }
    try {
        reporter.report(reporter.context, message);
    } catch (...) {
        // Reporting must not turn a controlled startup failure into terminate.
    }
}

struct LocalArgv {
    LPWSTR* value = nullptr;

    ~LocalArgv() {
        if (value != nullptr) {
            LocalFree(value);
        }
    }
};


// Parses full_command_line (including argv[0]) with CommandLineToArgvW and
// then applies the frozen LaunchOptions contract to arguments after argv[0].
// Allocation failures propagate to RunApplication's outer handlers.
bool ParseFullCommandLine(const wchar_t* full_command_line,
                          LaunchOptions* options, std::wstring* error) {
    options->Clear();
    if (full_command_line == nullptr || full_command_line[0] == L'\0') {
        return true;
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(full_command_line, &argc);
    if (argv == nullptr) {
        *error = L"启动参数错误：无法解析命令行";
        return false;
    }
    LocalArgv argv_holder{argv};

    std::vector<std::wstring_view> args;
    if (argc > 1) {
        args.reserve(static_cast<std::size_t>(argc - 1));
        for (int index = 1; index < argc; ++index) {
            args.emplace_back(argv[index]);
        }
    }

    LaunchOptionsError launch_error;
    if (!ParseLaunchOptions(args, options, &launch_error)) {
        *error = launch_error.message.empty() ? L"启动参数错误"
                                              : launch_error.message;
        return false;
    }
    return true;
}

}  // namespace

int RunApplication(HINSTANCE instance, int show_command,
                   ClipboardFactory clipboard_factory,
                   StartupErrorReporter report_error,
                   const wchar_t* full_command_line) {
    try {
        if (clipboard_factory == nullptr) {
            ReportStartupError(report_error, kStartupUnexpectedMessage);
            return kExitUnexpected;
        }

        LaunchOptions launch;
        std::wstring launch_error;
        if (!ParseFullCommandLine(full_command_line, &launch, &launch_error)) {
            ReportStartupError(report_error, launch_error.c_str());
            return kExitLaunchFailure;
        }

        // WinSCP "way 2": read the temporary/favorite PuTTY session before
        // creating any window or tab, so malformed arguments and registry
        // failures exit with a clear message and no empty UI. Passwords are
        // never accepted from the command line or pipes; the derived draft is
        // always confirmed in the connection dialog.
        PuttyLaunchPlan launch_plan;
        if (launch.mode == LaunchMode::kPuttyCompat) {
            PuttySessionInfo session_info;
            const PuttySessionReadResult session_result =
                ReadPuttySession(launch.putty_session, &session_info);
            if (!session_result.ok()) {
                ReportStartupError(
                    report_error,
                    session_result.message.empty() ? L"读取 PuTTY 会话失败"
                                                   : session_result.message.c_str());
                return kExitLaunchFailure;
            }
            ApplyPuttySessionOverrides(launch, &session_info);
            BuildPuttyLaunchPlan(session_info, &launch_plan);
        }
        if (launch.ignored_password_args) {
            if (!launch_plan.initial_notice.empty()) {
                launch_plan.initial_notice = kIgnoredPasswordWithPpkNotice;
            } else {
                launch_plan.initial_notice = kIgnoredPasswordNotice;
            }
        }

        auto clipboard = clipboard_factory();
        AppWindow window(instance, win32::DpiMetrics::QuerySystem(), true,
                         std::move(clipboard));
        if (!window.Create(show_command)) {
            const wchar_t* startup_error = window.startup_error();
            ReportStartupError(
                report_error,
                (startup_error != nullptr && startup_error[0] != L'\0')
                    ? startup_error
                    : kStartupCreateMessage);
            return kExitStartupFailure;
        }

        if (launch.mode == LaunchMode::kDefault) {
            // The window is visible before this modal prompt, so startup asks
            // for a target immediately. Canceling means the user does not want
            // an empty terminal window, so the process exits normally.
            bool canceled = false;
            if (!window.PromptInitialConnection(
                    &canceled, std::move(launch_plan.initial_notice)) &&
                canceled) {
                return kExitOk;
            }
        } else {
            // PuTTY/WinSCP session: always confirm in the pre-filled connection
            // dialog. Canceling exits without leaving an empty tab; any other
            // failure is reported and exits.
            bool canceled = false;
            std::wstring prompt_error;
            if (!window.PromptInitialConnectionWithDraft(
                    std::move(launch_plan.draft), launch_plan.focus_password,
                    &canceled, &prompt_error,
                    std::move(launch_plan.initial_notice))) {
                if (canceled) {
                    return kExitOk;
                }
                ReportStartupError(
                    report_error,
                    prompt_error.empty() ? L"连接对话框失败" : prompt_error.c_str());
                return kExitLaunchFailure;
            }
        }

        return window.RunMessageLoop();
    } catch (const std::bad_alloc&) {
        ReportStartupError(report_error, kStartupLowMemoryMessage);
        return kExitOutOfMemory;
    } catch (...) {
        ReportStartupError(report_error, kStartupUnexpectedMessage);
        return kExitUnexpected;
    }
}

}  // namespace sutty