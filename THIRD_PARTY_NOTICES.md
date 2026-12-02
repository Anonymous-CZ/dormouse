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

## 图标来源与待核实的授权

- 应用图标的原始位图为 `assets/app.png`。`assets/make_icon_master.py` 记录了对已有月牙时钟图稿的透明化处理，`assets/make_ico.py` 从 PNG 生成 `src/app.ico`。`assets/app.ico` 和 `src/app.ico` 的内容相同。随附材料中缺少原始图稿作者和再分发授权记录。
- `src/gui/icons.cpp` 中的界面图形可追溯到原工程 `src/icons.rs` 和 `design/desktop-ui-v3/prototype.html` 的内联 SVG。音量和截图图形的注释还提及 Lucide，并说明了重绘时的路径约束。现有材料未逐项注明原作者、所用上游版本及许可。

公开分发上述图标之前，需由权利人确认授权范围，或使用来源和许可可核验的替代资源。
