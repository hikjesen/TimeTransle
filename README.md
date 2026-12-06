# TimeTransle v0.2.0

TimeTransle 在 x64 Windows 上控制所选桌面程序的时间流速。可在 0.05× 到 8× 之间调速、暂停和单步推进。关闭控制器或断开连接后，目标恢复正常速度。

## 时间控制

- 通用程序使用六个 Win32 时间 API：`QueryPerformanceCounter`、`GetTickCount64`、`GetTickCount`、`timeGetTime`、`GetSystemTimeAsFileTime` 和 `GetSystemTimePreciseAsFileTime`。两个 FILETIME 接口共享虚拟系统时间。
- 通用程序可开启 `Sleep` / `SleepEx` 等待时间缩放，默认关闭。开启后，暂停期间的有限等待可以由单步操作唤醒。
- Unity Mono 和 IL2CPP 通过 `Time.timeScale` 和 `Time.deltaTime` 应用倍率，保留游戏设定的时间比例。暂停时单步放行一个有效帧。

控制器使用 Win32、WebView2 和 React。x64 控制器通过命名管道与目标进程内对应位数的 Hook 通信，x86 目标另用 32 位辅助程序。运行时需要 Microsoft Edge WebView2 Runtime。

## 默认全局快捷键

按住反引号键（<kbd>`</kbd>）再按下表中的键。快捷键、预设倍率和单步时长均可在设置中调整。

| 键 | 操作 |
| --- | --- |
| F1 / F2 / F3 | 应用预设 1 / 2 / 3，默认分别为 1×、0.4×、2.5× |
| F4 | 暂停或继续 |
| F6 | 暂停时单步，默认 16.67 ms |
| Esc | 显示或隐藏控制器 |

## 构建与测试

需要 Visual Studio 2022 的 C++ 桌面工具和 Windows SDK、CMake 3.28+、Node.js 24+ 和 npm 11+。在仓库根目录运行：

```powershell
npm.cmd ci --prefix ui
.\scripts\build-all.ps1 -Configuration Debug
.\scripts\test-all.ps1 -Configuration Debug
```

从 `out\build\windows-x64\bin\Debug\TimeTransleController.exe` 启动控制器。测试覆盖两种架构的虚拟时钟和 Unity 适配器，并由 x64 端到端测试程序对独立 x64 / x86 原生目标执行真实注入、4× 变速、Sleep 缩放、暂停微步进、断连自动恢复 1× 与二次重连验证。便携包由 `.\scripts\package.ps1` 生成到 `out\package`。

即时存读档原型已归档到 `archive/checkpoint-mvp` 分支。`master` 维护 v0.2.0 时间控制架构。
