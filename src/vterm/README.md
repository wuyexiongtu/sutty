# Terminal model (libvterm)

`src/vterm` 实现产品的终端模型：

- `VTermEngine`：管理 libvterm 生命周期、解析输入、处理 resize 与屏幕回调。
- `ScreenModel`：单线程持有引擎与紧凑滚动缓冲，提供真实 feed/resize/reset、光标与模式、damage，以及 `Snapshot(0)` / `SnapshotAt(top_offset)`。
- `Scrollback`：以 UTF-8 行加样式运行保存历史，受行数和字节双上限约束（默认 5,000 行 / 8 MiB，硬上限 20,000 行 / 32 MiB）；主屏行 ID 单调递增，`ED 3` 清除历史但不重置行 ID，备用屏内容不进入历史。
- `ScreenSnapshot`：供 UI 消费的纯值可见行快照。

`src/vterm` 只依赖自身目标与 C++ 标准库，公共头文件不暴露 `vterm.h`，也不依赖 `src/ssh`、`src/render` 或 Win32。应用层把 `ScreenSnapshot` 转换为渲染快照；会话 worker 负责驱动模型与发布帧。