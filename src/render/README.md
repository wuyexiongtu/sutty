# D2D renderer

P1-03/P1-04 放置 D2D 渲染器、DWrite 字体链、脏行与设备丢失重建。MVP 默认软件目标，硬件探测与 fallback 按 ADR-011 在 P1-03 接入。

P1-03a 当前模块：

- `d2d_renderer.h/.cpp`：`D2DRenderer` API、状态机和生命周期契约；C 批已接 `ID2D1HwndRenderTarget` 软件目标。
- `grid_layout.h/.cpp`：P1-03b 纯物理像素网格几何、光标占位数据与 `GridDamage` 行脏模型；不依赖 D2D、DPI 或 AppWindow。
- `tests/d2d_renderer_smoke.cpp`：独立 smoke，覆盖初始化、首帧、resize、discard/重建、连续 3 次创建失败转 fallback 和无效 HWND fallback。
- `tests/grid_layout_test.cpp`：96/168 DPI 对应的网格几何、居中、边界、非法输入与行脏合并测试。
- `tests/grid_smoke.cpp`：确定性 96 DPI 屏幕外可见窗口，验证 `120×36`、D2D ready、光标移动后的旧/新行 dirty、实际更新区域和关闭退出。
- `sutty_render` 静态库 alias `sutty::render`，只链接 `d2d1`；不依赖 `sutty_app`。

