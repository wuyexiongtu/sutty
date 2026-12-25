# Third-party dependencies

P1-01c freezes the Phase 0 dependency set and connects it to the CMake build.

## Runtime libraries

The runtime libraries are not copied into this repository. A build machine must provide the frozen vcpkg installation:

```text
%SUTTY_DEPS_ROOT%\vcpkg\installed\x64-windows-static\
```

Default `SUTTY_DEPS_ROOT` is the sibling `../deps` directory relative to the repository checkout; override it with the `SUTTY_DEPS_ROOT` CMake variable or environment variable when the frozen tree lives elsewhere.

| Component | Version | CMake target |
|---|---|---|
| libssh2 | 1.11.1#3 | `sutty::libssh2` |
| OpenSSL | 3.6.5#2 | `sutty::openssl` |
| zlib | 1.4 | `ZLIB::ZLIBSTATIC` |
| libvterm | 0.3.3 | `sutty::vterm` |

`vcpkg.json` and `vcpkg-configuration.json` pin the manifest view; `versions.json` pins installed library hashes. `check-deps.ps1` verifies the hashes.

## libvterm

The official `libvterm-0.3.3.tar.gz` is vendored under `vendor/` (80,024 bytes, SHA-256 `09156F43DD2128BD347CBEEBE50D9A571D32C64E0CF18D211197946AFF7226E0`). CMake extracts it into the build tree and compiles an unmodified `sutty_vterm` static library. Do not patch upstream sources; patch the wrapper or carry a documented patch in a later task.

## Validation

```powershell
pwsh -File third_party/check-deps.ps1
cmake --preset win7-x64-release
cmake --build --preset win7-x64-release
pwsh -File scripts/ci.ps1 -Configuration Both
```

The build also compiles `sutty_deps_probe`, which opens a libvterm instance and prints the linked libssh2/OpenSSL/zlib versions.
