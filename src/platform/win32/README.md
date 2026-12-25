# Win32 platform layer

P1-02 放置主窗口、消息循环、原生菜单骨架和 system DPI aware 实现。

- `dpi.h/.cpp`：Win7 可用的 `DpiMetrics`。通过 `GetDC` + `GetDeviceCaps(LOGPIXELSX/LOGPIXELSY)` 读取系统 DPI，`ScaleDip` 使用 `MulDiv`；不依赖 `GetDpiForWindow`、`GetSystemMetricsForDpi` 等 Win8+ API。
- 平台层不拥有窗口生命周期；窗口和布局在 `src/app`，本目录只放可在 Win7 上运行的 Win32 基础能力。
- 当前只支持 system DPI aware；跨不同 DPI 显示器由系统拉伸，限制已记录在 `docs/phase-1/p1-02d-build.md`。
