#include "clipboard_win32.h"
#include "startup.h"

#include <windows.h>

#include <cstdio>
#include <memory>
#include <string>

namespace {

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

bool Contains(const std::wstring& text, const wchar_t* needle) {
    return text.find(needle) != std::wstring::npos;
}

bool RunCase(const wchar_t* command_line, int expected_exit,
             const wchar_t* expected_needle, ReportCapture* capture) {
    *capture = ReportCapture{};
    const int exit_code = sutty::RunApplication(
        GetModuleHandleW(nullptr), SW_HIDE, &CountingClipboard,
        {&CaptureReport, capture}, command_line);
    return exit_code == expected_exit && capture->calls == 1 &&
           Contains(capture->message, expected_needle);
}

bool RunSilentFailureCase(const wchar_t* command_line,
                          const wchar_t* expected_needle) {
    ReportCapture capture;
    const int exit_code = sutty::RunApplication(
        GetModuleHandleW(nullptr), SW_HIDE, &CountingClipboard,
        {&CaptureReport, &capture}, command_line);
    return exit_code == sutty::kExitLaunchFailure && capture.calls == 1 &&
           Contains(capture.message, expected_needle);
}

}  // namespace

int main() {
    bool ok = true;
    const std::wstring suffix =
        std::to_wstring(GetCurrentProcessId()) + L"_" +
        std::to_wstring(GetTickCount64());

    // 1. Malformed -load must fail as a launch error before any window or
    // clipboard allocation.
    ReportCapture capture;
    ok &= RunCase(L"\"sutty.exe\" -load", sutty::kExitLaunchFailure,
                  L"-load 缺少会话名", &capture);

    // 2. Password transport forms are ignored instead of rejected: parsing
    // continues to the PuTTY session lookup. The missing session then fails
    // before window creation, and the supplied secrets are never echoed.
    const std::wstring missing =
        L"Sutty Launch Missing " + suffix;
    auto password_case = [&](const std::wstring& args,
                             const wchar_t* forbidden) {
        const std::wstring command =
            L"\"sutty.exe\" -load \"" + missing + L"\" " + args;
        return RunCase(command.c_str(), sutty::kExitLaunchFailure,
                       L"找不到 PuTTY 会话", &capture) &&
               !Contains(capture.message, forbidden) &&
               !Contains(capture.message, L"不接受任何密码传递参数");
    };
    ok &= password_case(L"-pw secret123", L"secret123");
    ok &= password_case(L"-pwfile \"\\\\.\\pipe\\p\"", L"\\\\.\\pipe\\p");
    ok &= password_case(L"-pwfile=\\\\.\\pipe\\p", L"\\\\.\\pipe\\p");
    ok &= password_case(L"--password=secret123", L"secret123");
    ok &= RunCase(L"\"sutty.exe\" --host example.com",
                  sutty::kExitLaunchFailure, L"不支持的参数", &capture);

    // 3. Quoted session names stay groupable through CommandLineToArgvW; a
    // missing session then fails in the registry stage (not in argument
    // parsing) before window creation. The removed --crash-dump switch is
    // rejected as an unsupported launch argument.
    const std::wstring quoted_session =
        L"\"sutty.exe\" -load \"Sutty Startup Test " + suffix + L"\"";
    ok &= RunSilentFailureCase(quoted_session.c_str(),
                               L"找不到 PuTTY 会话");

    ok &= RunCase(L"\"sutty.exe\" --crash-dump \"D:\\sutty test dumps\"",
                  sutty::kExitLaunchFailure, L"不支持的参数", &capture);

    ok &= g_clipboard_calls == 0;
    if (!ok) {
        std::printf("startup_launch failures=1 exit=1\n");
        return 1;
    }
    std::printf(
        "startup_launch parse=1 ignore_pw=1 ignore_pwfile=1 quoted=1 "
        "crashdump_removed=1 exit=0\n");
    return 0;
}