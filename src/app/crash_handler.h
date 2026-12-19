#pragma once

namespace sutty {

// Process exit codes; keep these values stable.
inline constexpr int kExitOk = 0;
inline constexpr int kExitStartupFailure = 1;
inline constexpr int kExitOutOfMemory = 2;
inline constexpr int kExitUnexpected = 3;

// Installs the L2/L3 handlers (unhandled exceptions and std::terminate).
// Call once, before creating any thread or window. The handlers never allocate
// memory, take locks, show UI, touch the file system, or write the registry.
// No crash dump is written.
void InstallCrashHandler() noexcept;

}  // namespace sutty