#pragma once

#include <windows.h>

#include <cstddef>
#include <string>

namespace sutty::ssh {

// Reads a file through its wide-character path. The bytes are raw: no code
// page conversion is applied, so this is suitable for both text (known_hosts)
// and binary (OpenSSH private keys) payloads.
//
// On failure the output is cleared and zeroed. win32_error receives the
// CreateFileW/GetFileSizeEx/ReadFile error, ERROR_FILE_TOO_LARGE when the
// file exceeds max_bytes, or ERROR_FILE_INVALID when the file changes size
// while it is being read. A missing file is reported as ERROR_FILE_NOT_FOUND
// or ERROR_PATH_NOT_FOUND; callers decide whether that is acceptable.
//
// The optional observer runs after each successful chunk and before the
// final size re-check. Production callers leave it null; tests use it to
// deterministically append to the file during the read and prove the
// concurrent-growth rejection path.
using ReadProgressObserver = void (*)(void* context);
bool ReadWidePathFile(const std::wstring& path, std::size_t max_bytes,
                      std::string* bytes, DWORD* win32_error,
                      ReadProgressObserver observer = nullptr,
                      void* observer_context = nullptr);

}  // namespace sutty::ssh
