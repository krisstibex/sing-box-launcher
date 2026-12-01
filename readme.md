# sing-box-launcher

A lightweight native Windows GUI launcher for [sing-box](https://github.com/SagerNet/sing-box).

**sing-box-launcher** 是一个基于原生 Win32 API 和 C++20 开发的 Windows 图形界面启动器，用于管理 sing-box 核心进程。无需依赖 Qt、Electron 等大型 UI 框架，保持轻量、快速启动和较低的资源占用。

## Features

- **Native Windows UI** — 使用 Win32 API 构建原生 Windows 图形界面。
- **Process Management** — 启动、停止和管理 sing-box 进程。
- **System Tray** — 支持系统托盘操作，可通过托盘菜单控制程序。
- **Log Viewer** — 提供日志查看窗口，读取 `sing-box.log`。
- **JSON Configuration** — 通过 `launcher.json` 配置程序路径、工作目录、启动参数等。
- **Process Cleanup** — 使用 Windows Job Object 管理进程，支持进程树清理。
- **Graceful Shutdown** — 优先尝试发送控制信号关闭进程，超时后执行强制终止。
- **Portable** — 支持相对程序目录解析路径，方便以便携式目录形式部署。
- **DPI Awareness** — 支持 Per-Monitor V2 高 DPI 感知。
- **UAC Support** — 通过 Windows Application Manifest 配置运行权限。

## Requirements

### Runtime

- Windows 10 / Windows 11
- sing-box

### Build

- CMake 3.25+
- Ninja
- C++20 compatible compiler
- MinGW-w64 或其他支持 Windows 的 C++ 工具链

本项目可使用 WinLibs MinGW-w64 工具链构建。

## Build

### 1. Clone

```powershell
git clone https://github.com/krisstibex/sing-box-launcher.git
cd sing-box-launcher
```

### 2. Configure

使用 MinGW-w64 和 Ninja：

```powershell
# scoop bucket add versions
# scoop install versions/mingw-winlibs-llvm-ucrt

$root = "$env:USERPROFILE\scoop\apps\mingw-winlibs-llvm-ucrt\current\bin"
$root = (Resolve-Path $root).Path.Replace('\', '/')

cmake -S . -B build -G Ninja `
    -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_CXX_COMPILER="$root/x86_64-w64-mingw32-g++.exe" `
    -DCMAKE_RC_COMPILER="$root/windres.exe"
```

### 3. Compile

```powershell
cmake --build build --parallel
```

编译成功后，程序位于：

```text
build/
└── bin/
    └── sing-box-launcher.exe
```

## Configuration

程序使用 `launcher.json` 管理启动配置。

可以在配置中设置：

- sing-box 可执行文件路径
- 工作目录
- 启动参数
- 启动和关闭行为

路径支持相对于 launcher 所在目录解析，便于将程序和 sing-box 放在同一个便携式目录中。

具体配置字段以项目实际实现为准。

## Usage

1. 将 `sing-box-launcher.exe` 放入 sing-box 目录或指定的便携式目录。
2. 根据需要创建或修改 `launcher.json`。
3. 确保配置文件指向正确的 sing-box 可执行文件和配置文件。
4. 启动 `sing-box-launcher.exe`。
5. 通过主窗口或系统托盘管理 sing-box 进程。
6. 在日志窗口中查看运行日志。

### Administrator Privileges

程序的运行权限由 `resources/app.manifest` 控制。

默认使用：

```xml
<requestedExecutionLevel level="asInvoker" uiAccess="false"/>
```

如果需要启动时请求管理员权限，可以修改为：

```xml
<requestedExecutionLevel level="requireAdministrator" uiAccess="false"/>
```

修改后需要重新编译。

### Start at Login
1. 在当前文件夹打开具有管理员权限的终端
2. 运行下面的powershell脚本
```powershell
$exe = (Resolve-Path ".\sing-box-launcher.exe").Path
$dir = Split-Path $exe
$task = "sing-box-launcher"

$action = New-ScheduledTaskAction `
    -Execute $exe `
    -WorkingDirectory $dir

$trigger = New-ScheduledTaskTrigger `
    -AtLogOn `
    -User "$env:USERDOMAIN\$env:USERNAME"

$principal = New-ScheduledTaskPrincipal `
    -UserId "$env:USERDOMAIN\$env:USERNAME" `
    -LogonType Interactive `
    -RunLevel Highest

Register-ScheduledTask `
    -TaskName $task `
    -Action $action `
    -Trigger $trigger `
    -Principal $principal `
    -Description "Start sing-box-launcher with administrator privileges at logon" `
    -Force
```

## Project Structure

```text
sing-box-launcher/
├── include/              # Header files
├── src/                  # C++ source files
│   └── main.cpp
├── resources/            # Windows resources
│   ├── app.rc
│   └── app.manifest
├── CMakeLists.txt
├── launcher.json
└── README.md
```

## Technologies

- C++20
- Win32 API
- Windows Common Controls
- CMake
- Ninja
- MinGW-w64

## License

License information is subject to the repository's license file.

---

**sing-box-launcher** — A lightweight native Windows launcher for sing-box.
