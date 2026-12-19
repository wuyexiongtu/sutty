#include "clipboard_win32.h"
#include "crash_handler.h"
#include "startup.h"

#include <windows.h>

#include <memory>

namespace {

std::unique_ptr<sutty::Clipboard> CreateClipboard() {
    return std::make_unique<sutty::Win32Clipboard>();
}

void ShowStartupError(void*, const wchar_t* message) {
    MessageBoxW(nullptr, message, L"sutty", MB_OK | MB_ICONERROR);
}

}  // namespace

int APIENTRY wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE,
                      _In_ LPWSTR command_line, _In_ int show_command) {
    (void)command_line;
    sutty::InstallCrashHandler();
    // command_line (lpCmdLine) omits argv[0]; RunApplication consumes the full
    // process command line so CommandLineToArgvW keeps the first real argument.
    return sutty::RunApplication(instance, show_command, &CreateClipboard,
                                 {&ShowStartupError, nullptr},
                                 GetCommandLineW());
}
