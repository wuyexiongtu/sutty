# D2D renderer

`src/render` 提供 Direct2D/DirectWrite 渲染与网格几何能力：

- `d2d_renderer.h/.cpp`：`D2DRenderer` 的生命周期、软件渲染目标、绘制与设备丢失重建逻辑。
- `grid_layout.h/.cpp`：纯物理像素网格几何、光标占位与行脏合并模型；不依赖 D2D、DPI 或 `AppWindow`。
- `text_chain.h/.cpp`、`text_run.h/.cpp`：字体链、文本运行与字形布局。

`src/render` 作为 `sutty::render` 静态库只依赖 D2D/DWrite 与核心库，不依赖 `sutty_app`。当前使用软件渲染目标，并在初始化失败时按重试与回退策略处理。