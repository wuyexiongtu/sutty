# SSH transport

`src/ssh` 实现 SSH 连接、认证、PTY、代理、跳板与主机密钥校验：

- `session.h/.cpp`：`SshSession` 抽象、配置与认证方式、`SshStage`/`SshError` 错误模型。
- `transport.h/.cpp`：带绝对 deadline 的 DNS/TCP 连接、libssh2 握手、主机密钥校验与代理选择；配置代理后绝不回退直连。
- `libssh2_session.h/.cpp`：密码、公钥（支持带口令私钥）与 keyboard-interactive 认证，以及 shell channel 的打开、轮询、读写、resize 与关闭。PTY/写入按预算失败关闭 transport，调用方需重建会话。
- `proxy_connector.h/.cpp`：HTTP CONNECT（challenge-first Basic，16 KiB 响应头上限）与 SOCKS5（RFC 1928/1929，支持 IPv4、域名与 IPv6 目标）连接器，代理读写复用绝对 deadline，凭据与认证字节在使用后清零。
- `host_key_trust.h/.cpp`：进程内存 `HostKeyTrustStore` 按 `host:port` 保存密钥类型与 blob，输出 OpenSSH 风格 `SHA256:<base64>` 指纹；密钥变化立即阻断且不覆盖原记录，不读写文件或注册表。
- `known_hosts.h/.cpp`：历史文件读取模块与底层单测对象，不进入生产认证链路。
- `connection_chain.h/.cpp`、`jump_tunnel.h/.cpp`、`loopback_bridge.*`、`loopback_listener.*`、`session_factory.*`、`tcp_keepalive.h`：多跳跳板与多层代理连接链、本地回环桥接、会话重建与 TCP keepalive 支持；每条连接链最多 4 个 SSH 跳板、4 个代理、8 个节点，各跳板与目标分别确认主机密钥。
- `keyboard_interactive.*`、`win_file.*`、`net_deadline.h`、`socket_handle.h`、`release_retry.h`：认证回调桥、Win32 文件处理、deadline 与资源管理辅助。

生产路径不读取或写入 `known_hosts`；未知主机密钥由应用层弹出 SHA-256 指纹确认，信任决定仅保存在进程内存，退出即清空。