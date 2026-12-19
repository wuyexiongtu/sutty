# Session worker

`src/session` 是 SSH 会话、终端模型与 Win32 UI 之间的边界。单个 `SessionWorker` 在独立线程上持有一个 `SshSession` 和一个 `ScreenModel`，UI 只接收不可变的 `FrameSnapshot`。

公共头文件不暴露 libssh2、libvterm、Win32 或 `HWND` 类型。`SessionObserver` 的通知只负责唤醒 UI，不携带帧也不直接绘制。

## 职责与行为

- **生命周期**：`Start()` 在同步校验后异步启动；连接、认证或打开 shell 失败通过状态与 `kStateChanged` 上报。`RequestStop()` 幂等且异步；手动重连由 `RequestReconnect()` 在已断开状态按新预算发起。
- **输入与尺寸**：输入命令队列有界（256 条 / 64 KiB），`PostInput`、`PostKey`、`PostMouse` 全部成功或失败且不写入半截数据；resize 为 latest-wins。按键与鼠标编码在 worker 线程上基于实时终端模式完成。
- **帧发布**：初始帧、resize 帧与最终帧绕过节流；普通输出约 60 Hz 合并发布。双帧邮箱在满时形成背压，`SessionFrameGate` 严格校验 generation 与尺寸。
- **滚动与复制**：`PostScroll()` 为 latest-wins 历史偏移请求，备用屏恒为 0 并在输出、resize、停止时钳制；`CopyText()` 在主屏按文本范围生成 UTF-8（`\n` 分行），带超时。
- **搜索与远端查询**：`PostSearch`/`PostRevealLine` 以 latest-wins 方式发布结果；`PostRemoteHistoryRequest` 通过只读 exec 通道读取远端 shell 历史；`PostCdDirectoryRequest` 以请求槽读取远端目录候选，带防抖、超时与每个 worker 的 LRU 缓存。
- **状态与安全**：`status()` 线程安全，错误文本不含凭据或终端字节；停止、关闭与配置销毁路径清理 secrets。

`CreateSessionWorker()` 返回的 worker 持有配置（含凭据），observer 在 worker 到达 `kClosed`/`kFailed` 前必须保持有效。