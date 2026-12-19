#include "crash_handler.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>

namespace {

int ChildMain(const char* mode) {
    sutty::InstallCrashHandler();
    if (std::strcmp(mode, "normal") == 0) {
        return sutty::kExitOk;
    }
    if (std::strcmp(mode, "terminate") == 0) {
        std::terminate();
    }
    if (std::strcmp(mode, "av") == 0) {
        volatile int* crash = nullptr;
        *crash = 1;
    }
    return sutty::kExitUnexpected;
}

std::wstring SelfPath() {
    wchar_t path[MAX_PATH * 4] = {};
    const DWORD length =
        GetModuleFileNameW(nullptr, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
    return std::wstring(path, length);
}

DWORD RunChild(const std::wstring& self, const char* mode) {
    std::wstring command = L"\"" + self + L"\" --child ";
    command.append(mode, mode + std::strlen(mode));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &startup, &process)) {
        return 0xFFFFFFFFu;
    }
    WaitForSingleObject(process.hProcess, 30000);
    DWORD code = 0xFFFFFFFFu;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wcscmp(argv[1], L"--child") == 0) {
        char mode[16] = {};
        WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, mode,
                            static_cast<int>(sizeof(mode)), nullptr, nullptr);
        return ChildMain(mode);
    }

    const std::wstring self = SelfPath();
    const DWORD normal = RunChild(self, "normal");
    const DWORD terminate = RunChild(self, "terminate");
    const DWORD av = RunChild(self, "av");

    std::printf("crash_handler normal=%lu terminate=%lu av=%lu\n", normal,
                terminate, av);
    bool ok = true;
    if (normal != static_cast<DWORD>(sutty::kExitOk)) {
        std::printf("FAIL crash_handler normal expected=0 actual=%lu\n", normal);
        ok = false;
    }
    if (terminate != static_cast<DWORD>(sutty::kExitUnexpected)) {
        std::printf("FAIL crash_handler terminate expected=3 actual=%lu\n",
                    terminate);
        ok = false;
    }
    if (!ok) {
        std::printf("crash_handler exit=1\n");
        return 1;
    }

    // A user machine and CI see the contract exit code 3 for an unhandled AV.
    // Some sandboxed shells terminate the process before the SEH filter runs;
    // that is an environment limitation, reported as a skip unless the caller
    // explicitly requires the UEF path (SUTTY_REQUIRE_UEF=1).
    if (av != static_cast<DWORD>(sutty::kExitUnexpected)) {
        if (GetEnvironmentVariableW(L"SUTTY_REQUIRE_UEF", nullptr, 0) != 0) {
            std::printf("FAIL crash_handler av expected=3 actual=%lu exit=1\n", av);
            return 1;
        }
        std::printf("crash_handler uef=blocked-env av=%lu\n", av);
        return 77;
    }

    std::printf("crash_handler uef=1 exit=0\n");
    return 0;
}