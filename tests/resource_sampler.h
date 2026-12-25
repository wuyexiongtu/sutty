#pragma once

#include <windows.h>

#include <psapi.h>

#include <cstdint>

namespace sutty::test {

// P2-06a-2: shared, test-only process resource sampler. P2-06d uses the same
// seam to compare one worker with eight live workers. K32GetProcessMemoryInfo
// is resolved dynamically so this header does not add a PSAPI.dll import to
// the PE-gated test executables.
struct ProcessResourceSample {
    bool memory_valid = false;
    bool handles_valid = false;
    std::uint64_t private_bytes = 0;
    std::uint64_t working_set_bytes = 0;
    std::uint32_t handle_count = 0;
};

inline ProcessResourceSample SampleProcessResources() noexcept {
    ProcessResourceSample sample;

    using GetProcessMemoryInfoFn =
        BOOL(WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 != nullptr) {
        const FARPROC raw =
            GetProcAddress(kernel32, "K32GetProcessMemoryInfo");
        if (raw != nullptr) {
            const auto get_memory_info =
                reinterpret_cast<GetProcessMemoryInfoFn>(raw);
            PROCESS_MEMORY_COUNTERS_EX counters{};
            if (get_memory_info(
                    GetCurrentProcess(),
                    reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&counters),
                    static_cast<DWORD>(sizeof(counters))) != FALSE) {
                sample.memory_valid = true;
                sample.private_bytes =
                    static_cast<std::uint64_t>(counters.PrivateUsage);
                sample.working_set_bytes =
                    static_cast<std::uint64_t>(counters.WorkingSetSize);
            }
        }
    }

    DWORD handles = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &handles) != FALSE) {
        sample.handles_valid = true;
        sample.handle_count = static_cast<std::uint32_t>(handles);
    }
    return sample;
}

inline std::uint64_t ResourceDelta(std::uint64_t after,
                                   std::uint64_t before) noexcept {
    return after >= before ? after - before : 0;
}

}  // namespace sutty::test
