# Win32 platform layer

Win7 可用的 Win32 基础能力，供应用层复用：

- `dpi.h/.cpp`：`DpiMetrics` 通过 `GetDC` 与 `GetDeviceCaps(LOGPIXELSX/LOGPIXELSY)` 读取系统 DPI，`ScaleDip` 使用 `MulDiv`；不依赖 `GetDpiForWindow`、`GetSystemMetricsForDpi` 等 Win8+ API。
- 平台层不拥有窗口生命周期；窗口、布局与交互位于 `src/app`。
- 当前仅支持 system DPI aware；跨不同 DPI 显示器时由系统拉伸，属于已知限制。