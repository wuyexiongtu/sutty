# OpenSSL / libssh2 vcpkg overlays

This directory is copied from the Phase 0 frozen build environment:

```text
<SUTTY_DEPS_ROOT>\overlays
```

- `openssl/` supplies the static OpenSSL build configuration and Perl/NASM handling used by the frozen vcpkg port.
- `libssh2/` applies `fix-debug-pdb.diff`, which removes upstream's Debug `/Zi` override so vcpkg's `/Z7` embeds symbols in the static library. Use `scripts/build-libssh2-debug.ps1` for the reproducible Debug rebuild.

These are build-time overlays, not runtime dependencies. Do not edit them without re-running the dependency freeze and hash checks.
