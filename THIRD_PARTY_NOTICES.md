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

## 图标素材（自绘）

- 应用图标与界面图形均为本项目自绘素材：`assets/app.png`（应用图标原图）→ `assets/make_ico.py` → `src/app.ico`；界面图形按 `src/gui/icons.cpp` 的绘制路径自绘实现，不引用任何第三方图标库。
- 素材由项目权利人创作，随源码与发行包一并分发，无需另行取得授权。
