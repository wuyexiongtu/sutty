#include "crash_handler.h"

#include <windows.h>

#include <exception>

namespace sutty {
namespace {

// AUD-88: one-shot gate shared by the unhandled-exception filter and the
// std::terminate handler. A second entry (for example a fault raised while
// terminating) dies immediately instead of recursing.
volatile LONG g_handling_crash = 0;

LONG WINAPI CrashFilter(EXCEPTION_POINTERS*) noexcept {
    // L2 of the P4-03 contract: no allocation, locks, UI, file or registry
    // writes. AUD-88: ExitProcess runs DLL_PROCESS_DETACH, which can deadlock
    // when the crashing thread already holds the heap/loader lock.
    // TerminateProcess skips DllMain and preserves the frozen exit code.
    if (InterlockedCompareExchange(&g_handling_crash, 1, 0) != 0) {
        TerminateProcess(GetCurrentProcess(),
                         static_cast<UINT>(kExitUnexpected));
        return EXCEPTION_EXECUTE_HANDLER;
    }
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(kExitUnexpected));
    return EXCEPTION_EXECUTE_HANDLER;
}

void OnTerminate() noexcept {
    // L3: std::terminate is process-fatal, including an unrecoverable worker
    // join failure. Do not unwind or show a CRT dialog. AUD-88: same
    // termination path and one-shot gate as CrashFilter.
    if (InterlockedCompareExchange(&g_handling_crash, 1, 0) != 0) {
        TerminateProcess(GetCurrentProcess(),
                         static_cast<UINT>(kExitUnexpected));
        return;
    }
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(kExitUnexpected));
}

}  // namespace

void InstallCrashHandler() noexcept {
    SetErrorMode(SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(&CrashFilter);
    std::set_terminate(&OnTerminate);
}

}  // namespace sutty