# OpenSSL / libssh2 vcpkg overlays

本目录内容来自固定的构建环境：

```text
<SUTTY_DEPS_ROOT>\overlays
```

- `openssl/` 提供固定的 OpenSSL 静态构建配置以及 Perl/NASM 处理，供 vcpkg 端口使用。
- `libssh2/` 应用 `fix-debug-pdb.diff`，移除上游在 Debug 下追加的 `/Zi` 覆盖参数，使 vcpkg 的 `/Z7` 把符号嵌入静态库。可用 `scripts/build-libssh2-debug.ps1` 可复现地重建 Debug 库。

这些是构建期 overlay，不是运行时依赖。修改后必须重新运行依赖哈希校验。