# TimeTransle v0.3.1

TimeTransle 在 x64 Windows 上控制所选桌面程序的时间流速，可在 0.05× 到 8× 之间调速、暂停和单步推进。关闭控制器或断开连接后，目标恢复正常速度。

## 时间控制

- 通用程序使用六个 Win32 时间接口：`QueryPerformanceCounter`、`GetTickCount64`、`GetTickCount`、`timeGetTime`、`GetSystemTimeAsFileTime` 和 `GetSystemTimePreciseAsFileTime`。
- 通用程序可选开启 `Sleep` / `SleepEx` 等待时间缩放，默认关闭。
- Unity Mono 和 IL2CPP 通过 `Time.timeScale` 和 `Time.deltaTime` 应用倍率。

## 软渲染与即时存读档

软渲染启动器在独立影子目录启动游戏，使用 DXVK 2.7.1、Mesa 26.3.1 的 Lavapipe / llvmpipe 与 DSOAL r699 + OpenAL Soft 1.25.2 音频软件管线，不改动原游戏目录。该模式提供 3 个内存即时存读档槽位。读档会恢复游戏快照与音频流状态，并将 VirtualClock 锚定到存档时的虚拟时间。

软渲染运行时需先准备 DXVK 2.7.1、Mesa 26.3.1 与 DSOAL / OpenAL Soft 文件，再在仓库根目录运行：

```powershell
./scripts/stage-runtime.ps1 -CacheDir 'C:\path\to\runtime-cache'
```

控制器使用 Win32、WebView2 和 React。x64 控制器通过命名管道与目标进程内对应位数的 Hook 通信，x86 目标另用 32 位辅助程序。运行时需要 Microsoft Edge WebView2 Runtime。

## 默认全局快捷键

按住反引号键（<kbd>`</kbd>）再按下表中的键。快捷键、预设倍率和单步时长均可在设置中调整。

| 键 | 操作 |
| --- | --- |
| F1 / F2 / F3 | 应用预设 1 / 2 / 3，默认分别为 1×、0.4×、2.5× |
| F4 | 暂停或继续 |
| F5 | 即时存档当前槽位（软渲染模式） |
| F6 | 暂停时单步，默认 16.67 ms |
| F9 | 即时读档当前槽位（软渲染模式） |
| Esc | 显示或隐藏控制器 |

## 构建、测试与打包

需要 Visual Studio 2022 的 C++ 桌面工具和 Windows SDK、CMake 3.28+、Node.js 24+ 和 npm 11+。在仓库根目录运行：

```powershell
npm.cmd ci --prefix ui
./scripts/build-all.ps1 -Configuration Release
./scripts/test-all.ps1 -Configuration Release
Push-Location ui; npm.cmd run check; Pop-Location
./scripts/package.ps1 -Configuration Release -Version 0.3.1
```

便携包生成到 `out\package`。`stage-runtime.ps1` 用于把本地准备好的运行时文件复制到 `runtime\`，随后打包脚本会将其连同运行时许可清单一起纳入便携包。
