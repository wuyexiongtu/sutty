# sutty 第三方依赖与许可证

> 日期：2026-11-29
> 范围：`sutty` 的运行时库、构建工具链和许可证义务
> 结论：运行时依赖固定为 libssh2 1.11.1#3 + OpenSSL 3.6.5#2 + zlib 1.4 + libvterm 0.3.3；项目自身采用 MIT（根目录 `LICENSE`），第三方许可证文本随发布包保留

## 1. 依赖决定

运行时依赖固定为下表版本，triplet 为 `x64-windows-static`，Release 静态链接，CRT 为 `/MT`。依赖来源是 vcpkg 端口加一个仅在构建期使用的 OpenSSL overlay；不改变库版本。

本文件是**依赖与许可证记录**，不是法律意见，也不替项目选择开源许可证。

## 2. 运行时依赖

| 组件 | 版本 / 端口 | 上游来源 | 源码包校验 | 许可证 | 安装产物（SHA-256 / bytes） |
|---|---|---|---|---|---|
| libssh2 | `1.11.1#3`，features `core;openssl;zlib` | `libssh2/libssh2`，tag `libssh2-1.11.1` | SHA-512 `616efcd7f5c1fb1046104ebce70549e4756e2a55150efa2df5bb7123051d3bf336023cedcbfe932cd7c690a0b4d1f1a93c760ea39f1dba50c2b06d0945dca958` | BSD-3-Clause | `libssh2.lib`：`18DFC259FAC16C9A5BF353C58F1DEAD5D7359F1FE38BDF6D32C8D6523796030A` / 2,334,564 |
| OpenSSL | `3.6.5#2` | `openssl/openssl`，tag `openssl-3.6.5` | SHA-512 `40f0b346a9a5cf4cb37f1ecebdc74750c39a95783710061bfac58964883b0831543ecee0aee9f747ea093781b13c58a543b0b935d222519e3cb19648d77a0276` | Apache-2.0 | `libssl.lib`：`154BB7E0AB32DC34FC4407FC3E39851FFBF63CD694CA451D2266A7E71D104EFD` / 10,942,838；`libcrypto.lib`：`EBBA4F49688080A6C7A2CAF1A101CEA4D210EBCC57368C3E8530D7BB90A326F2` / 48,170,174 |
| zlib | `1.4` | `madler/zlib`，tag `v1.4` | SHA-512 `67f3ce120210a69aa05cece6f76d5f45b50d947c095169f0d699732d0182d7d04aec1af56a3fc6bbcc2af91a57e099cd73980b17f7d96ad90aeabbeaafbf1cbc` | Zlib | `libzs.lib`：`CE44E47B56CE1B693E300B12D14A626B023AD437BDF0DEADCF8FD3DE0B1CFE29` / 437,248 |
| libvterm | `0.3.3` | 官方 release tarball；VCS 对照 `neovim/libvterm` tag `v0.3.3` = `9d6d2112335080312ef8c36667fa717ded4f7daf` | SHA-256 `09156F43DD2128BD347CBEEBE50D9A571D32C64E0CF18D211197946AFF7226E0` / 80,024 bytes | MIT | `sutty_vterm.lib`（含本地补丁）：`F44B73E509060D9127AC49B944097FD0A854A08C6DDC2474F361BEB170884C2B` / 155,674 |

说明：

- zlib 的 CMake 包暴露的是 `ZLIB::ZLIBSTATIC`，文件名是 `libzs.lib`，不是 `zlib.lib`。
- libvterm 的源码来自官方 tarball，不是 VCS checkout；GitHub tag 只用于 commit 对照。上游 0.3.3 只提供 Makefile，MSVC 构建使用外部 CMake wrapper。源码只保留一处本地补丁（见 §9），其余未修改。
- 上表的安装产物哈希是当前 `..\deps\vcpkg\installed\x64-windows-static\lib` 和 `build\win7-x64-release\third_party\libvterm\Release\sutty_vterm.lib` 的实际值。

## 3. 构建配置

| 项 | 固定值 |
|---|---|
| vcpkg 可执行版本 | `2026-10-29-139f2e53438b1529e178f6295bc563f4e0de734f` |
| vcpkg 仓库 commit | `ba33ef1a2fb3c6519e819cd767bb8fd1677f1323`（2026-11-27） |
| triplet | `x64-windows-static` |
| ABI triplet hash | `eca2da80635ab2c07b3592e5fdc5cafd82a38de9f2fb433b26c5990c53b92538-22bb7bf0b38facf83b667d9c31515db80243d3806d795d57a6bb825915ed30a1-34423399a946c3fbabc27fbe8378a3d18985fb1b` |
| Visual Studio | Community 2019 `16.11.37903.5` |
| MSVC toolset / cl | `14.29.30133` / `19.29.30159.0` |
| CMake | `3.31.12`（`cmake.exe`） |
| 目标平台 | Windows 7 SP1 x64，`_WIN32_WINNT=0x0601` |
| 语言/运行时 | C++17 / C11，Release，`/MT` 静态 CRT |

libssh2 构建命令：

```powershell
..\deps\vcpkg\vcpkg.exe install libssh2[openssl]:x64-windows-static `
  --overlay-ports=..\deps\overlays `
  --clean-after-build --no-print-usage
```

OpenSSL 静态配置：`no-shared no-module`、`enable-static-engine`、`enable-capieng`、`no-tests no-docs no-apps`。因此运行产物不依赖 `libssl-3-x64.dll` / `libcrypto-3-x64.dll`，也没有 `openssl.exe`。

**OpenSSL overlay 属于固定构建配置**：

- overlay 路径：`..\deps\overlays\openssl`；
- Perl：`..\deps\mingw-perl-pkgs\mingw64\bin\perl.exe`，5.42.2，`MSWin32-x64-multi-thread`；
- NASM：`..\deps\nasm\nasm-3.02\nasm.exe`；
- 还必须保留 `libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll`。

换机器重建时缺 overlay、Perl DLL 或 NASM 路径，OpenSSL `Configure` 会失败。这是**构建环境风险**，不是运行时风险。

### 3.1 Debug 第三方符号

**根因**：libssh2 上游 `src/CMakeLists.txt` 在 MSVC Debug 下追加 `/Zi /Od`，覆盖 vcpkg 已有的 `/Z7`。`/Zi` 把 CodeView 写入外部 `libssh2_static.pdb`，而 `vcpkg_copy_pdbs()` 只处理 DLL，不复制静态库的 PDB，导致 Debug 链接时每个 libssh2 对象报 `LNK4099`，第三方帧不可符号化。

**修复**：`third_party/overlays/libssh2/fix-debug-pdb.diff` 只删除上游追加的 `/Zi`，保留 `/Od`，使 Debug 编译参数保持 `/MTd /Z7 /Ob0 /Od /RTC1`。符号因此嵌入每个 `.obj` 和最终 `libssh2.lib`，不再依赖外部 PDB。

Debug 库重建使用 `scripts/build-libssh2-debug.ps1`：

```powershell
.\scripts\build-libssh2-debug.ps1
```

脚本会校验源码归档 SHA-512、应用 overlay patch、用 CMake 3.31.12 和 VS 2019 构建 `libssh2_static`，再安装到 `installed\x64-windows-static\debug\lib`。**单独运行 vcpkg 安装会重新产生 `/Zi` 版本，之后必须再运行该脚本**。

当前 Debug 产物：

| 项 | 值 |
|---|---|
| `debug\lib\libssh2.lib` 大小 | 1,817,778 bytes |
| SHA-256 | `12A72E7ECD6DFD6511C0ACF167B6D40F3C547FE5CE552E605B9BA6EE51AD4AE7` |
| Release `lib\libssh2.lib` | 未重建；保持 `18DFC259FAC16C9A5BF353C58F1DEAD5D7359F1FE38BDF6D32C8D6523796030A` / 2,334,564 bytes |

验证：`dumpbin /section:.debug$S` 可在 Debug 库中看到 `.debug$S` 段；库内检索 `libssh2_static.pdb` 为 0 次；移除 `/IGNORE:4099` 后，`sutty.exe` 和两个 Debug 测试目标链接的 `LNK4099` 均为 0；项目 PDB 中可见 `libssh2_session.c` 等第三方源文件记录。Release 链接参数和产物未改变。

## 4. 许可证文本与义务

许可证原文已复制到 `docs/third-party/`，并逐项校验与源文件 SHA-256 一致：

| 文件 | 大小 | SHA-256 |
|---|---:|---|
| `libvterm-0.3.3-LICENSE.txt` | 1,098 | `66C627CF44F0C59DAF81BA442E62E9B3D3CD1091A41E116DE5EA9058A57BBBA7` |
| `libssh2-1.11.1-copyright.txt` | 1,959 | `F7F9633CF9FF2F1333F3D7CE46973A8716A4D2A2815AD56F30D437D5FEA7BAFE` |
| `openssl-3.6.5-copyright.txt` | 10,175 | `7D5450CB2D142651B8AFA315B5F238EFC805DAD827D91BA367D8516BC9D49E7A` |
| `zlib-1.4-copyright.txt` | 1,002 | `E32FF4E00D9D94930537635291DA39E7E612703334BF6FDE8C7F1686FE8A45A2` |

发布时的最低义务：

- **libvterm（MIT）**：在所有副本或实质部分中保留版权声明和许可声明。
- **libssh2（BSD-3-Clause）**：保留版权声明、条件条款和免责声明；不得用 libssh2 名义为产品背书。
- **OpenSSL（Apache-2.0）**：附带 Apache-2.0 许可证文本，保留版权/专利/商标声明；当前安装包没有单独的 `NOTICE` 文件，若上游后续提供 `NOTICE`，发布包必须一并附带。不得暗示 OpenSSL 项目为产品背书。
- **zlib（Zlib）**：保留版权声明和许可声明；不得把作者/来源误标为产品作者。未修改 zlib 源码，不需要额外标注修改。
- **分发形态**：安装包/发布压缩包必须带 `docs/third-party/` 下的四份文本；如果产品改为动态链接，需重新评估“库文件随包分发”的通知位置。
- **项目自身许可证**：`sutty` 已于 2026-11-29 采用 MIT，根目录有 `LICENSE`；这不是第三方许可证的替代。发布包仍需附带 `docs/third-party/` 下的第三方许可证文本，不能把 MIT 当作任一第三方库的许可证。

本文件只记录事实和最低义务，不构成法律意见；正式发布前仍需项目所有者/法务复核。

## 5. 构建工具（不随运行时库分发）

| 工具 | 版本 | 许可证 | 说明 |
|---|---|---|---|
| CMake | 3.31.12 | BSD-3-Clause | 构建工具，不进入产品运行时 |
| vcpkg | 2026-10-29 | MIT | 依赖管理器；vcpkg 仓库自身有 LICENSE |
| Visual Studio / MSVC | 2019 16.11.37903.5 | Microsoft EULA | `/MT` 会把静态 CRT 链入产物；发布前需确认 Microsoft 再分发条款 |

## 6. 复现与核验

```powershell
# vcpkg 版本和 commit
..\deps\vcpkg\vcpkg.exe version
git -C ..\deps\vcpkg rev-parse HEAD

# 依赖列表
..\deps\vcpkg\vcpkg.exe list --triplet x64-windows-static

# 安装库哈希
Get-FileHash ..\deps\vcpkg\installed\x64-windows-static\lib\libssh2.lib -Algorithm SHA256
Get-FileHash ..\deps\vcpkg\installed\x64-windows-static\lib\libssl.lib -Algorithm SHA256
Get-FileHash ..\deps\vcpkg\installed\x64-windows-static\lib\libcrypto.lib -Algorithm SHA256
Get-FileHash ..\deps\vcpkg\installed\x64-windows-static\lib\libzs.lib -Algorithm SHA256

# 产品依赖哈希校验
powershell -NoProfile -ExecutionPolicy Bypass -File .\third_party\check-deps.ps1

# 产品 libvterm 静态库
Get-FileHash build\win7-x64-release\third_party\libvterm\Release\sutty_vterm.lib -Algorithm SHA256
```

## 7. 当前限制

- 项目级 `LICENSE` 已采用 MIT（2026-11-29）；`NOTICE`/第三方许可证文本仍需随发布包附带，这是发布合规项。
- 完整可复现构建需要把 overlay、Perl DLL、NASM 路径固化到仓库或构建镜像。
- 当前没有自动 SBOM。发布前建议由 vcpkg 的 SPDX 元数据生成 SBOM，并把 `docs/third-party/` 纳入安装包。
- 本文件只覆盖当前实际链接的四个运行时库；新增依赖必须重新走同一套版本/许可证固定流程。

## 8. 校验保证等级

`third_party/check-deps.ps1` 有两种模式，保证强度不同，不能互相替代：

| 模式 | 触发 | 校验对象 | 能发现什么 | 发现不了什么 |
|---|---|---|---|---|
| 默认（本地依赖树） | 本地 `build.ps1` / `ci.ps1` 不加 `-SourceOnly` | `deps\vcpkg\installed\x64-windows-static\lib` 下 `libssh2.lib` / `libssl.lib` / `libcrypto.lib` / `libzs.lib` 的 SHA-256，以及 libvterm 源码 tarball 的 SHA-256 | 任何字节级漂移：换了端口版本、被别的构建覆盖、手工替换产物 | 产物是否由声明的源码构建（只证明"这份字节与固定清单一致"） |
| `-SourceOnly` | CI（`windows-2022`） | `vcpkg-configuration.json` 的 `default-registry.baseline`（40 位十六进制）、overlay 路径存在性、`vcpkg.json` 存在性、libvterm 源码 tarball SHA-256 | 版本/基线漂移、overlay 缺失、libvterm 源码被替换 | 编译后的静态库字节（MSVC 静态库不可复现，CI 必然与固定值不同） |

由此产生一条必须遵守的发布纪律：

- **CI 绿灯不等于"链接进发布包的二进制与固定清单一致"**，它只证明"按固定 baseline 从源码重建成功"。信任从"产物哈希"转移到"vcpkg baseline + 端口定义"。
- 发布构建应在完整依赖树上运行一次默认模式（不加 `-SourceOnly`），并确认输出 `sutty dependencies: OK`。
- 若 baseline 指向的端口内容在上游被改写（vcpkg 固定 baseline 会固定端口版本，但 registry 本身仍是外部依赖），`-SourceOnly` 无法发现哈希级差异；这是有意的取舍，不再视为缺陷。

## 9. 本地 vendor 补丁

libvterm 0.3.3 的 `parser.c` 在 CSI 参数解析中按 `;` 无条件执行 `csi.argi++` 再写 `args[argi]`，没有 `CSI_ARGS_MAX`（16）边界检查。`args[16]` 与 `parser.callbacks` 重叠，17 个以上参数的 CSI 序列会写坏回调表，下一次分发解引用坏指针崩溃（对端可控，属远程 DoS / 内存破坏）。

- 补丁形态：不改 tarball（SHA-256 仍为固定值），在 `third_party/libvterm/CMakeLists.txt` 中于解压后做一次带标记的幂等文本替换；`parser.c` 布局若变化会 `FATAL_ERROR` 而不是静默跳过。
- 语义：`argi` 达到 `CSI_ARGS_MAX - 1` 后不再递增，多余参数丢弃，终结字节照常结束序列；合法的 16 参数序列不受影响。
- 验证：40 个空参数不再引发崩溃，`sutty_terminal_contract` 覆盖 CSI 参数越界检查。
- 升级 libvterm 时必须重新核对上游是否已修复；已修复则删除本补丁并重算 §2 的 `sutty_vterm.lib` 哈希。
