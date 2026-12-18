# 第三方声明

## JSON for Modern C++ 3.11.3

Windows 客户端内嵌 `third_party/nlohmann/json.hpp`。该单头文件标注 MIT，包含下列版权署名。源码或二进制分发中应随附相应的版权和许可声明。[上游版本](https://github.com/nlohmann/json/releases/tag/v3.11.3) · [上游许可](https://github.com/nlohmann/json/blob/v3.11.3/LICENSE.MIT)

- Copyright 2013–2023 Niels Lohmann
- Copyright 2016–2021 Evan Nemerson
- Copyright 2018 The Abseil Authors
- Copyright 2008–2009 Björn Hoehrmann
- Copyright 2009 Florian Loitsch

```text
MIT License

Copyright (c) 2013-2022 Niels Lohmann

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## 公历日期换算

`src/timeutil.cpp` 的 `days_from_civil` 和 `civil_from_days` 使用 Howard Hinnant 的公历换算公式。作者在原文中写道：“But the formulas are good. Consider these donated to the public domain.” 此说明的范围是换算公式。[Chrono-Compatible Low-Level Date Algorithms](https://howardhinnant.github.io/date_algorithms.html#Summary)

## Lucide Icons（lucide-static 1.94.0）

软件界面的矢量图标（`src/gui/lucide_icons.h`，供截图工具栏与主窗口 / 页面 / 浮层共用）使用开源图标库 [Lucide](https://lucide.dev) 的 `lucide-static` 1.94.0 路径数据：`move`、`square`、`circle`、`slash`、`arrow-up-right`、`pencil`、`highlighter`、`grid-3x3`、`type`、`circle-dot`、`zoom-in`、`undo-2`、`redo-2`、`copy`、`save`、`pin`、`x`、`trash-2`，以及 `house`、`folder`、`alarm-clock`、`power`、`moon`、`sun`、`plus`、`check`、`info`、`triangle-alert`、`circle-alert`、`clock`、`alarm-clock-check`、`menu`、`chevron-right`、`chevron-down`、`shield`、`timer`、`volume-2`、`activity`、`scan`、`settings`。Lucide 以 ISC 许可发布；其中源自 Feather 的图标采用 MIT 许可。完整许可与署名见 [`third_party/lucide/LICENSE`](third_party/lucide/LICENSE)。

## 图标素材（其余自绘）

- 应用图标为本项目自绘素材：`assets/app.png`（应用图标原图）→ `assets/make_ico.py` → `src/app.ico`。
- 素材由项目权利人创作，随源码与发行包一并分发，无需另行取得授权。
