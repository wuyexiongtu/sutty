# SSH transport

P1-05 放置 libssh2 会话、认证、known_hosts、pty 与 resize。

P1-05a-1 已建立 `session.h` / `session.cpp` 的稳定 contract：会话配置与认证方式、
`SshStage` / `SshError` 错误模型、无网络参数校验，以及后续 libssh2 实现使用的
`SshSession` 抽象接口。P1-05a-2 在此 contract 上接入传输与 host key。

P1-05a-2 已新增 `SshTransport`（DNS/TCP deadline、libssh2 handshake、host key
校验）和只读 `KnownHosts`。`KnownHosts` 只加载 OpenSSH 格式文件，缺失文件视为
空库，未知或变更的 host key 分别映射到 `host_key_unknown` / `host_key_changed`，
不会自动接受或写回。`SshTransport::session()` 只在 host key 匹配后返回底层
libssh2 session，供 P1-05a-3 认证使用。

P2-03a-1 新增 `host_key_trust.h/.cpp`：进程内存的 `HostKeyTrustStore` 按
`host + port` 保存 `key_type + key_blob`，host 仅做 ASCII 大小写归一化；key
type 或 blob 任一变化返回 `changed` 且不覆盖原记录。`HostKeyFingerprintSha256`
返回 OpenSSH 风格的 `SHA256:<base64-no-padding>`，只用于展示；store 本身不读写
文件/注册表、不接 UI，也不发起网络连接。生产 `SshTransport::Connect()` 尚未
接入该 store。

P2-03a-2a 给 `SshEndpointConfig` 增加 `SshHostKeyVerifier` seam。握手拿到
host key 后由 verifier 做决定；该 seam 在 a2a 时仍允许空 verifier 回退到
P1 `KnownHosts`，以便分阶段迁移。

P2-03a-2b 把返回值扩展为 `SshHostKeyVerdict`（`kAccept` / `kReject` /
`kChanged`）：`kChanged` 映射 `host_key_changed`，`kReject` 与异常映射
`host_key_unknown`。AppWindow 在 `StartSession` / `StartSessionOnTab` 中注入
`HostKeyPromptBroker` verifier：首次未知 key 在 UI 线程弹出原生 SHA-256 指纹
确认（默认取消），同样端点同 key 的并发请求共享一次确认，已信任 key 复用，
变化 key 直接阻断且不覆盖内存记录。取消、密钥变化、关闭标签/窗口都会唤醒
等待中的 worker；取消/变化后的标签回到空白可复用状态。详见
`docs/phase-2/p2-03a-2b-host-key-prompt.md`。

P2-03a-3 移除生产 `SshTransport::Connect()` 中的 `KnownHosts` 读取和
`SUTTY_SSH_KNOWN_HOSTS` 环境引导。成功握手后若 endpoint 没有
`host_key_verifier`，连接以 `host_key_unknown` / `kConfig` 失败；有 verifier
时按三态决定。真实/契约测试改用显式 accept-all verifier 或进程内
`HostKeyTrustStore`，不再创建或读取 known_hosts 临时文件。`KnownHosts`
模块本身保留为历史底层单测对象，不进入产品连接路径。详见
`docs/phase-2/p2-03a-3-host-key-trust-migration.md`。

P1-05a-3 的 a-3-0 已把会话配置拆为 `SshEndpointConfig`、`SshTerminalConfig` 和
`SshAuthConfig`，并把 `SshSession::Connect()` 改为只接收 endpoint + terminal；
`SshTransport::Connect()` 只依赖 endpoint，新增 `remaining_timeout_ms()` 供后续
认证和 channel 复用同一 deadline。

a-3-1 已新增 `Libssh2Session` 和 `CreateSshSession()` 工厂。`Libssh2Session`
按值组合 `SshTransport`，`Connect()` 只完成传输与 host key 校验，`Close()` 幂等。

a-3-2、a-3-3、a-3-4 已分别实现 password、publickey 和 keyboard-interactive
认证；`Authenticate()` 支持三种方式，凭据和 keyboard 响应使用严格 UTF-8 转换，
失败后保持可重试连接，超时/IO 致命错误关闭连接。keyboard-interactive 的 C 回调
桥位于 `keyboard_interactive.h/.cpp`，只在一次 libssh2 调用期间替换
`abstract`，响应内存交给 libssh2 释放。a-3-5 补齐状态/重试/超时/秘密清理矩阵：
真实连接 deadline 过期、libssh2 认证超时和服务端断链分别验证 `kTimeout`/
`kIo` 致命关闭；认证回调内重入被拒绝；错误 detail 和 `FormatSshError()` 不
包含测试秘密。a-3-6 时 `OpenShell()`、`Resize()`、`Poll()`、`Read*()`、
`Write()` 仍显式返回未实现错误；这些已在 P1-05a-4 实现（见下）。AppWindow、
连接对话框、配置持久化、代理/跳板和 known_hosts 持久化仍未实现。

a-3-6 已收口：`scripts/ci.ps1 -Configuration Both -Test -CheckPe` 在 Release/
Debug 下均 47/47，`sutty CI: OK`，`sutty_libssh2_session_contract_test.exe`
已纳入 x64/PE32+/subsystem 6.1 的 PE gate。真实 Ubuntu 和 Win7 SP1 x64 均验证
password、publickey（无口令/带口令）和 keyboard-interactive 三条成功路径；
Win7 本地 contract 无真实 env 时只跳过真实项，仍 `exit=0`。`stall`/`drop`
故障轨迹和 `publickey method-not-offered` 矩阵仍分别以 a-3-5、a-3-3 的独立
证据为准。

P1-05a-4 的 a-4-0 已冻结 channel/pty/shell/I/O 契约：`OpenShell()` 需要
`kAuthenticated`，成功后进入 `kShell` 且重复调用幂等；`Resize()`/`Poll()`/
`Read*()`/`Write()` 只在 `kShell` 可用。`Poll` 的 `timeout_ms` 必须非负，
`closed` 表示 channel EOF/本地关闭，`Read` 的零字节需结合 `closed` 判断；
`Write` 按全写或失败处理，失败后不承诺已发送字节数，调用方不能盲目重放。
a-4-0 只增加状态/参数门禁和本地 contract。a-4-1 已把 `OpenShell()` 接到真实
libssh2 channel：按剩余 deadline 打开 session channel、请求 pty、启动 shell，
成功后进入 `kShell`；`kShell` 重复调用不创建第二个 channel。pty/shell 失败
先保留 libssh2 原始错误，再释放 channel：可重试错误回 `kAuthenticated`，
timeout/socket/protocol 级错误关闭 transport 并置 `kFailed`。`Close()` 按
channel close/free → transport close → `kClosed` 执行。真实 Ubuntu Release/
Debug 已验证 `real_shell=1`；独立 `PermitTTY no` sshd 验证 pty 拒绝后
`real_pty_denied=1`、状态回 `kAuthenticated`。

a-4-2 已实现 `Poll()`/`ReadStdout()`/`ReadStderr()`/`Write()`。`Poll()` 通过
`libssh2_poll` 等待 stdout/stderr/close 事件，不消费数据；`writable` 由 channel
写窗口计算，是 level 状态，正超时结果可能同时为 `timeout=true`。`Read*()`
在非阻塞模式下读取对应 stream，`EAGAIN`/`CHANNEL_CLOSED`/0 返回 0 且无错误。
`Write()` 以 5000 ms 预算循环等待 `POLLOUT` 并累计完整写入；超时、半写后
无法继续或 channel 关闭都会关闭 transport 并置 `kFailed`，调用方必须重建
session。真实 Ubuntu Release/Debug 已验证 `real_shell_io=1`：`printf`/`cat`
命令输出可读，Poll 不消费数据，0/正超时/负值门禁和 would-block 路径通过。
PTY 的 stderr 由服务端合并，`ReadStderr` 的正向 extended-data 用例仍需要
无 PTY channel。

a-4-3 已实现 `Resize()`：在 `kShell` 下校验零值和 `INT_MAX` 上界，使用
blocking 模式、5000 ms 上界发送 `libssh2_channel_request_pty_size_ex`，
成功后才更新本地 `terminal_.columns/rows`。非致命 resize 错误保持 `kShell`
和旧尺寸；timeout/socket/protocol 级错误关闭 transport 并置 `kFailed`。
真实 Ubuntu Release/Debug 已验证 `real_shell_resize_eof=1`：`stty size`
从 `24 80` 变为 `30 100`、`40 120`，非法 resize 不改变远端尺寸；写入
`exit` 后 `Poll.closed=true`，EOF 后 `Close()` 两次均保持 `kClosed`。
a-4-4 已在 Win7 SP1 x64 上验证同一真实 contract：
`real_shell_io=1`、`real_shell_resize_eof=1`、`real=1`、`exit=0`；
本地 contract 同样 `exit=0`，完整 CI Both 47/47 且 PE gate 通过。

P2-04a-0 已冻结代理契约。`SshEndpointConfig` 新增 `SshProxyConfig proxy`，
默认 `SshProxyType::kNone`，直连行为不变；`SshStage` 新增 `kProxyConnect` /
`kProxyAuth` / `kProxyResponse` / `kProxyProtocol`，`SshErrorSource` 新增
`kProxy`，并同步 diagnostics、session 文本和 worker 映射。
`ValidateSshProxyConfig()` 校验 HTTP CONNECT / SOCKS5 的 host、port 与可选
用户名密码；`SshProxyConfig::ClearSecrets()` 与
`SshEndpointConfig::ClearSecrets()` 只清除代理密码，`SshSessionConfig::ClearSecrets()`
同时清理认证和代理 secret。

P2-04a-1 已实现 HTTP CONNECT 生产路径：`ProxyConnector` 以目标 host/port +
绝对 deadline 接收请求，`HttpConnectProxyConnector` 负责代理 DNS/TCP、
`CONNECT host:port HTTP/1.1`、Basic 认证、2xx/407/非 2xx/畸形响应分级和
16 KiB header 上限；`MSG_PEEK` 只消费 header，保留隧道后的 SSH banner。
`SshTransport::Connect()` 在 `kHttpConnect` 时移入 connector 返回的
`UniqueSocket`，绝不回退直连。代理密码、Basic token 和请求在作用域结束清零，
错误 detail 不含凭据。新增 `sutty_proxy_connector_contract` 覆盖确定性矩阵，
并在 WSL Ubuntu 22.04.5 + OpenSSH 8.9p1 上取得真实 handshake `real=1`。详见
`docs/phase-2/p2-04a-1-http-connect.md`。

P2-04a-2 已实现 SOCKS5 生产路径：`Socks5ProxyConnector` 支持 RFC 1928
方法协商、RFC 1929 用户名密码认证、IPv4/域名/IPv6（含方括号与数字 scope）
目标编码、REP 错误码分级和完整 BND 消费；所有代理读写复用同一绝对 deadline，
超时映射 `kProxyConnect / kWinsock / WSAETIMEDOUT`。`SshTransport::Connect()`
的 `kSocks5` 分支改为创建 connector 并移入返回的 `UniqueSocket`，不再
fail-closed，也不回退直连。代理密码和 RFC 1929 auth 字节在作用域/析构时清零。
`sutty_proxy_connector_contract` 新增 SOCKS5 契约、transport 映射和可选真实
隧道用例；WSL Ubuntu 22.04.5 + OpenSSH 8.9p1 取得
`real=1 real_socks5=1 exit=0`。详见 `docs/phase-2/p2-04a-2-socks5.md`；连接对话框
代理字段仍在 P2-04b。
