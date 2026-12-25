// R-11: serialize GUI tests across independent CTest processes. CTest's
// RUN_SERIAL/RESOURCE_LOCK only coordinates one ctest invocation, while
// Release and Debug trees may be launched concurrently. A global named mutex
// held for the lifetime of the child test covers that case.
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>

namespace {

// AUD-41: the longest GUI test TIMEOUT is 180 s (app_window_multi_session);
// keep a margin so a concurrent CTest tree waits instead of mutex_timeout.
constexpr DWORD kMutexWaitMs = 240000;

std::wstring QuoteArgument(const std::wstring& value) {
    std::wstring quoted = L"\"";
    for (wchar_t ch : value) {
        if (ch == L'"') {
            quoted += L"\\\"";
        } else {
            quoted += ch;
        }
    }
    quoted += L"\"";
    return quoted;
}

HANDLE CreateKillOnCloseJob() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        std::fwprintf(stderr, L"gui_test_launcher: CreateJobObject failed %lu\n",
                      GetLastError());
        return nullptr;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &info, sizeof(info))) {
        std::fwprintf(stderr,
                      L"gui_test_launcher: SetInformationJobObject failed %lu\n",
                      GetLastError());
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argv[1] == nullptr || argv[1][0] == L'\0') {
        std::fwprintf(stderr, L"gui_test_launcher: missing test executable\n");
        return 2;
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Global\\sutty-gui-test-focus");
    if (mutex == nullptr) {
        std::fwprintf(stderr, L"gui_test_launcher: CreateMutex failed %lu\n",
                      GetLastError());
        return 2;
    }

    const ULONGLONG wait_start = GetTickCount64();
    const DWORD wait = WaitForSingleObject(mutex, kMutexWaitMs);
    const ULONGLONG mutex_wait_ms = GetTickCount64() - wait_start;
    if (wait == WAIT_TIMEOUT) {
        std::fwprintf(
            stderr,
            L"gui_test_launcher: mutex_timeout wait_ms=%llu limit_ms=%lu\n",
            static_cast<unsigned long long>(mutex_wait_ms), kMutexWaitMs);
        CloseHandle(mutex);
        return 2;
    }
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        std::fwprintf(stderr,
                      L"gui_test_launcher: WaitForSingleObject failed %lu\n",
                      GetLastError());
        CloseHandle(mutex);
        return 2;
    }
    if (wait == WAIT_ABANDONED) {
        std::fwprintf(stderr,
                      L"gui_test_launcher: mutex_abandoned=1 wait_ms=%llu\n",
                      static_cast<unsigned long long>(mutex_wait_ms));
    } else {
        std::fwprintf(stderr, L"gui_test_launcher: mutex_wait_ms=%llu\n",
                      static_cast<unsigned long long>(mutex_wait_ms));
    }

    HANDLE job = CreateKillOnCloseJob();
    if (job == nullptr) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 2;
    }

    std::wstring command_line;
    for (int i = 1; i < argc; ++i) {
        if (!command_line.empty()) {
            command_line += L' ';
        }
        command_line += QuoteArgument(argv[i]);
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(
        argv[1], command_line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
        nullptr, nullptr, &startup, &process);
    if (!started) {
        std::fwprintf(stderr, L"gui_test_launcher: CreateProcess failed %lu\n",
                      GetLastError());
        CloseHandle(job);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 2;
    }

    if (!AssignProcessToJobObject(job, process.hProcess)) {
        std::fwprintf(stderr,
                      L"gui_test_launcher: AssignProcessToJobObject failed %lu\n",
                      GetLastError());
        TerminateProcess(process.hProcess, 2);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(job);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 2;
    }

    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        std::fwprintf(stderr, L"gui_test_launcher: ResumeThread failed %lu\n",
                      GetLastError());
        TerminateProcess(process.hProcess, 2);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(job);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 2;
    }

    std::fwprintf(stderr, L"gui_test_launcher: child_pid=%lu\n",
                  process.dwProcessId);

    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 2;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return static_cast<int>(exit_code);
}
