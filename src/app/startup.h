#pragma once

#include <windows.h>

#include <memory>

#include "clipboard.h"

namespace sutty {

// AUD-01b: the production entry point and deterministic startup tests share
// this boundary. Both callbacks are plain function pointers so creating the
// boundary itself cannot allocate before RunApplication's try/catch is active.
using ClipboardFactory = std::unique_ptr<Clipboard> (*)();

struct StartupErrorReporter {
    void (*report)(void* context, const wchar_t* message) = nullptr;
    void* context = nullptr;
};

inline constexpr wchar_t kStartupCreateMessage[] =
    L"Unable to create the sutty main window.";
inline constexpr wchar_t kStartupLowMemoryMessage[] =
    L"sutty: not enough memory to start.";
inline constexpr wchar_t kStartupUnexpectedMessage[] =
    L"sutty: unexpected startup error.";
inline constexpr wchar_t kIgnoredPasswordNotice[] =
    L"已忽略传入密码；请手动输入，并在 WinSCP 中关闭“传递密码到 PuTTY”";
inline constexpr wchar_t kIgnoredPasswordWithPpkNotice[] =
    L"已忽略传入密码，且不支持 PuTTY .ppk 私钥；请在 WinSCP 中关闭“传递密码到 PuTTY”";

// Additional startup exit code for WinSCP/PuTTY-compatible launch failures
// (invalid arguments, unreadable PuTTY session, or a rejected initial
// connection prompt). Existing codes stay unchanged:
// 0 normal exit, 1 Create() failure, 2 std::bad_alloc, 3 unexpected exception.
inline constexpr int kExitLaunchFailure = 4;

// Returns 0 on a normal message-loop exit, 1 when Create() fails, 2 on
// std::bad_alloc, 3 on any other startup exception, and 4 on a controlled
// command-line, PuTTY registry, or initial connection failure.
// full_command_line, when non-null, must be a complete command line including
// argv[0] (as returned by GetCommandLineW()) and is parsed with
// CommandLineToArgvW. Passing nullptr preserves the normal no-argument startup
// used by existing deterministic entry tests. The reporter must tolerate being
// called during a low-memory condition and should only display the message
// without allocating.
int RunApplication(HINSTANCE instance, int show_command,
                   ClipboardFactory clipboard_factory,
                   StartupErrorReporter report_error,
                   const wchar_t* full_command_line = nullptr);

}  // namespace sutty
