# 本机工具链记忆

最后核对：2026-12-26

本机已安装并可用的 Windows C++ 工具链如下：

- Visual Studio Community 2026，安装目录 `E:\Software\VisualStudio`
- Visual Studio 实例版本 `18.9.1+12112.369`
- CMake `4.3.1-msvc1`
- CMake 路径 `E:\Software\VisualStudio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`
- CTest 路径与 CMake 同目录
- Ninja 路径 `E:\Software\VisualStudio\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe`
- MSBuild 路径 `E:\Software\VisualStudio\MSBuild\Current\Bin\amd64\MSBuild.exe`
- MSVC 工具集 `14.51.36231`
- Windows SDK `10.0.26100.0`
- 当前项目生成器 `Visual Studio 18 2026`
- 当前目标平台 `x64`

PowerShell 环境没有把这些工具加入 PATH。项目构建时直接调用 Visual Studio 自带 CMake：

```powershell
$cmake = 'E:\Software\VisualStudio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake --build build --config Debug --parallel
& $cmake --build build --config Release --parallel
& ($cmake -replace 'cmake.exe$', 'ctest.exe') --test-dir build -C Debug --output-on-failure --no-tests=error
& ($cmake -replace 'cmake.exe$', 'ctest.exe') --test-dir build -C Release --output-on-failure --no-tests=error
```

本机运行中的睡鼠管家可能是桌面上的旧版 `3.40.16`。构建、测试和打包不应启动、停止或替换该进程。
