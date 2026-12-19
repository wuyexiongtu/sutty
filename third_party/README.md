# Third-party dependencies

本目录固定运行时依赖版本并接入 CMake 构建。

## Runtime libraries

运行时库不复制进本仓库。构建机需提供固定版本的 vcpkg 安装树：

```text
%SUTTY_DEPS_ROOT%\vcpkg\installed\x64-windows-static\
```

`SUTTY_DEPS_ROOT` 默认指向仓库同级的 `../deps`，可通过同名 CMake 变量或环境变量覆盖。

| Component | Version | CMake target |
|---|---|---|
| libssh2 | 1.11.1#3 | `sutty::libssh2` |
| OpenSSL | 3.6.5#2 | `sutty::openssl` |
| zlib | 1.4 | `ZLIB::ZLIBSTATIC` |
| libvterm | 0.3.3 | `sutty::vterm` |

`vcpkg.json` 与 `vcpkg-configuration.json` 固定 manifest 视图；`versions.json` 固定已安装库的哈希，`check-deps.ps1` 用于核验。

## libvterm

官方 `libvterm-0.3.3.tar.gz` 随仓库保存在 `vendor/`（80,024 字节，SHA-256 `09156F43DD2128BD347CBEEBE50D9A571D32C64E0CF18D211197946AFF7226E0`）。CMake 会把归档解压到构建树并编译静态库 `sutty_vterm`；不修改归档本身，本地安全补丁在 `third_party/libvterm/CMakeLists.txt` 中对解压后的源码做带校验的幂等替换。

## Validation

```powershell
pwsh -File third_party/check-deps.ps1
cmake --preset win7-x64-release
cmake --build --preset win7-x64-release
pwsh -File scripts/ci.ps1 -Configuration Both
```

构建还会生成 `sutty_deps_probe`，用于验证链接到的 libvterm、libssh2、OpenSSL 与 zlib 版本。