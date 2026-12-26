# 渲染后端抽象（阶段 1 地基）

本阶段不是把现有页面一次性改成 Direct2D，而是先把「字体规格 -> 文本测量/绘制」和
「一张可绘制的画布」收口成可替换接口。现有 GDI+ 页面继续走原路径，行为不变；
后续阶段 2 才能按页面逐步迁移，并用同一份离屏像素对照验收。

## 代码位置

- `src/gui/render/font_spec.h`
  - 全工程唯一的 font 编号映射（`0=正文13 … 7=小号加粗11`）。
  - 不 include `<windows.h>` / gdiplus / d2d，可直接在纯单测里验证。
- `src/gui/render/canvas.h`
  - `TextEngine` 最小契约：`measure_text` / `draw_text`。
  - `Canvas` 继承 `TextEngine`，再加 `clear` / `fill_rect` / `fill_rounded_rect`。
  - 坐标全部是 96-DPI 逻辑单位；`measure_text` 返回逻辑宽度，不乘 DPI 缩放。
- `src/gui/render/canvas_gdi.cpp`
  - `GdiCanvas`：包装现有 `Gdiplus::Graphics`，字体表从 `font_spec.h` 取。
  - 文字渲染提示与现有 `window.cpp` 规则一致（≥150% DPI 用灰度抗锯齿，否则 ClearType）。
- `src/gui/render/canvas_d2d.cpp`
  - `D2dCanvas`：Direct2D `ID2D1DCRenderTarget` + DirectWrite `IDWriteTextFormat`。
  - 只实现最小可用集合；创建失败返回 `valid()==false` 的对象，调用方可无感回退 GDI+。
- `src/gui/render/gdi_font_cache.cpp`
  - widgets 与 `GdiCanvas` 共用同一份 GDI+ 字体缓存；`reset_font_cache()` 只释放这一份。
- `src/gui/render/controls.cpp`
  - Canvas 版基础控件：卡片 / 按钮 / 徽章 / InfoBar / 分段 / 滑块 / 开关。
  - 迁移中的页面用这些函数，避免 D2D 页面和 GDI 页面各写一套样式。
- `src/gui/text_layout.h` / `src/gui/render/text_layout.h`
  - UTF-8 截断、避头尾、按宽度折行只保留一份纯逻辑；GDI 页面传 `measure_text`，
    Canvas 页面传 `Canvas::measure_text`。
- `test/test_render_canvas.cpp`
  - 在离屏 GDI+ Bitmap / 32bpp DIB 上分别验证：字体表映射、非零测量、真正写入像素、
    图标路径落墨、非法参数安全空操作，以及 GDI / D2D 测量宽度处于同一数量级。

## 为什么用 DC render target

主窗口当前是「内存 DC 双缓冲 + `BitBlt`」：`on_paint` 建好内存 DC，GDI+ 画完再整幅贴到窗口。
`ID2D1DCRenderTarget` 可以直接绑定同一块内存 DC，不需要改窗口生命周期；换成
`ID2D1HwndRenderTarget` 会把 DPI、呈现和窗口销毁顺序一起重写。后者更适合阶段 2 全量迁移时
再评估，不是这一版的最小改动。

## 当前边界（刻意保留）

- `Canvas` 当前覆盖「矩形、圆角矩形、单行文本、Lucide 图标」，不覆盖渐变、图片、裁剪、
  世界变换栈；设置/软件控制等复杂页面仍由 GDI+ 控件绘制。
- 侧栏导航（`page_nav.cpp`）已切换到 `FrameContext::canvas()`；设置页和性能监控页默认使用
  `D2dCanvas`，其它页面当前仍默认使用 `GdiCanvas`，D2D 创建失败时自动回退；
  这是逐页迁移的第一个样板，主窗口的其余页面尚未切换。
- 主页（`page_home.cpp`）已切换到 Canvas 版控件；除倒计时/系统时间这类动态文字外，
  迁移前后的离屏截图逐像素一致。
- 设置页（`page_settings.cpp`）已切换到 Canvas 版控件与文本折行；迁移前后离屏截图
  逐像素一致（`diff bbox = None`）。
- 软件控制页（`page_programs.cpp`）已切换到 Canvas 版卡片/徽章/开关/按钮与文本折行；
  软件配置、表单和流水线编辑都走同一后端。
- 唤醒页（`page_wake.cpp`）与计划中心（`page_plan_center.cpp`）已切换；计划列表的图标、
  徽章、开关/分段、倒计时和表单输入框外框都通过同一 Canvas 后端绘制。
- 性能监控页（`page_metrics.cpp`）已切换：实时读数格、占用榜、告警开关/阈值和传感器
  状态全部走 Canvas；采集与绘制仍严格分离。
- 显示与音量页（`page_display.cpp`）和截图页（`page_screenshot.cpp`）已完成切换，
  包括滑块/步进、声音锁幅度条、亮度/音量列表、截图选项和快捷键行。
- `FrameContext::canvas()` 是懒创建：设置页和性能监控页真正调用时优先建 `D2dCanvas`，其它页面建 `GdiCanvas`，
  power_alert /
  quick_panel 这类复用 `FrameContext` 的轻量窗口不付构造成本。
- 同一次布局计算内不能混用 GDI / D2D 的测量结果：两套字体的字距与 hinting 不同，实测
  同一串中文宽度比约为 `0.93`。迁移时必须整页切换后端，而不是一半 GDI 测量、一半 D2D 绘制。

## 验证

```powershell
cmake --build build --config Release --target test_render_canvas --parallel
ctest --test-dir build -C Release -R test_render_canvas --output-on-failure
```

正常输出应包含两类断言：GDI / D2D 都「测量返回非零宽高」且「draw_text 真的写入像素」，
以及 `D2D 参数非法时返回 invalid 对象，调用方可回退 GDI`。测试不创建窗口，可在 CI 的
无桌面环境运行。

## 阶段 2 的接入顺序

1. ~~让 `FrameContext` 持有一个 `Canvas`（先固定 `GdiCanvas`，行为与现在完全一致）。~~
2. ~~先迁侧栏导航：它只依赖矩形、文字和图标，适合验证 Canvas 与旧控件是否逐像素一致。~~
3. 所有主窗口页面已完成 Canvas 迁移；下一阶段转入 UI 视觉与交互优化。
4. 每迁完一页，用 `--screenshot-page=NAME` 的离屏 PNG 做逐像素对照，并保留 GDI 后端回退。
5. 全部页面迁完后，再把 `FrameContext` 的 `gfx()` 依赖从页面 API 中移除，最后评估是否继续
   使用 `ID2D1DCRenderTarget` 或切换到窗口渲染目标。
