# 开发及交接指南

当前为 Qt 5 Widgets / C++17 的 Linux 原生 CMake 工程。MVP 冻结在本地驱动软件包检测、预检与受控安装升级；本次归档不扩展功能。新功能顺序以 [ROADMAP.md](../ROADMAP.md) 为准。

按任务查阅[文档中心](README.md)。修改预检或安装流程前，对照[详细设计](DETAILED-DESIGN.md)、[协议定义](BACKEND-PROTOCOL.md)和[安全设计](SECURITY-DESIGN.md)。选择回归范围时参照[测试计划](TEST-PLAN.md)和[验收标准](ACCEPTANCE.md)。

## 1. 主要模块

| 文件 | 职责 |
| --- | --- |
| `src/main.cpp` | QApplication、参数校验和默认窗口 |
| `src/ui/MainWindow.cpp/.h` | 主窗口、检测及计划展示、确认、状态反馈、可访问性对象标识 |
| `src/ui/LogView.cpp/.h` | 信号与日志处理、脱敏、容量/分批限制、简洁与完整视图、导出 |
| `src/core/DriverController.cpp/.h` | 检测与安装任务状态机、计划确认、QProcess 生命周期、退出结果 |
| `src/backend/driver/DriverBackend.cpp/.h` | 原生系统/包查询、可信部署检查、异步预检进程及严格结果解析 |
| `src/platform/SystemInfo.h` | 有限输入的 os-release 解析、CPU/DEB 架构规范化及目标平台判断 |
| `src/backend/driver/preflight.py` | 只读资源快照、ZIP/DEB 安全核对、包及计划检测、APT 原生计划解析与事务校验辅助 |
| `src/backend/driver/preflight.qrc` | 将 helper 和适配安装脚本嵌入 Qt 资源 |
| `install.sh` | 自主开发的原驱动安装脚本及 GUI 适配，执行原生 APT/DPKG 业务流程 |
| `start-gui.sh` | 本地候选启动校验及普通用户启动 |
| `tests/`、`tools/` | QtTest、Python、AT-SPI 与参数化开发验证工具 |

整体调用方向：`MainWindow → DriverController → DriverBackend → Python / 安装脚本 → 系统 APT/DPKG`。状态、日志及结果沿反方向返回，UI 不同步等待长时间业务。当前没有独立下载服务或固件工具层。

## 2. 关键业务流程与协议

### 系统与资源预检

读取 `/etc/os-release`，查询 `uname -m`、`dpkg --print-architecture`；能够解析麒麟 V10 与 UOS 20 的部分表示形式及 x86_64、ARM64、LoongArch，不过只允许目标麒麟 V10 x86_64/amd64。未知或矛盾信息阻断真实预检。

资源以可执行程序目录为基准。特定文件名、大小、SHA-256、DEB 清单和目标系统/架构存在固定规则。Python helper 在受限、独立的工作目录中核对文件身份、ZIP 条目安全性，读取 DEB 原生元数据并与系统包状态比较。不同任务绑定任务 ID，过期结果不得污染当前 UI；预检进程及其子进程需有明确退出和回收策略。

预检通过当前构建内嵌的脚本进行只读 APT 模拟，读取原生依赖计划，不建设第二套求解器。`--gui-check` 是普通用户预览模式。对正常同版本组件使用精确版本约束，禁止非预期删除、降级及其他冲突动作。空间、包管理锁与依赖信息必须区分观察和确定的执行条件。

### 权限及真实执行

实际业务只允许固定可信路径的 `install.sh --gui`，通过 `/usr/bin/pkexec --disable-internal-agent` 使用系统正常认证。前端绑定 `install.sh` 编译时 SHA-256，校验受控目录、文件身份、权限、相关摘要及批准记录。仅仅预检通过不代表授权或用户计划确认完成。

脚本通过固定 stdout 标记向控制器传递状态：`GPU_GUI_PLAN_V1`（附计划数据）、`GPU_GUI_CONFIRM_V1`、`GPU_GUI_INSTALLING_V1`、`GPU_GUI_SUCCESS_V1`；业务诊断 stderr 交给日志组件。控制器验证协议顺序与状态，不因日志文字或单个成功标记就判定安装完成。退出码 15 表示取消，21 表示无需安装，正常成功退出还要满足脚本完整逐包核验等条件。

确认后复验系统状态和目标/依赖内容及计划，借助原生 APT 事务 hook 核对实际包动作与摘要。使用 `install-pending` 进行未确认完成事务的持久联锁；不自动清除、不自动重试、回退或重启。正常终态须核对包及依赖状态、原生包管理一致性，不把 GPU 功能记为已验证。

### 日志与 UI

保留稳定 objectName 及可访问性语义；分批更新日志，脱敏及容量限制先于展示。简洁视图仅作显示层语义映射，不改变完整日志留存与 `QSaveFile` 导出原文语义。当前工程保留 Qt 5.12 兼容，避免引入更高版本 Qt 独有 API。

## 3. 构建与调试

按 [安装指南](INSTALL.md) 的 CMake 命令构建 Debug 和 Release，Qt SDK 与运行库要对应，不向系统目录直接覆盖库。Debug 模拟入口标记非实测，部分测试注入只编译到 `driver-gui-test-core`，Release 应拒绝测试参数。附加 QtTest 失败信息、CMake 构建输出及最小可复现步骤；不提交真实设备日志、内部路径等敏感证据。

## 4. 自动化测试

CMake 注册 `phase1-gui`、`phase1-system`、`phase1-backend`、`phase1-log`、`phase2-archive`、`phase2-backend`、`phase2-plan`。QtTest 默认 offscreen。三个无资源回归套件（system/backend/log）和模拟 GUI 测试命令见安装指南。

全量测试依赖经批准的原始驱动资源、真实摘要及隔离目录。工具在每轮专用私有运行目录验证源清单、实际可执行文件、APT/DPKG 状态和自产资源生命周期。公开基线仅参数化了环境路径和连接配置，保留固定目标系统、SDK 版本和真实资源约束；不能宣称任意 Linux 环境均可复现。不要伪造合成数据以替代真实资源断言。

`tests/test_phase02_tools.py`、`tests/test_phase02_native_tools.py` 是原生工具的独立合成回归。前者在 Windows 上需要 Python、Git Bash 和 PowerShell 7.4+，从根目录运行 `python -I -B tests/test_phase02_tools.py`；后者在 Linux x86_64 普通用户下运行 `/usr/bin/python3 -I -B tests/test_phase02_native_tools.py`，测试自产进程回收、配置校验及 fixture 隔离。

桌面端使用 `tests/test_atspi.py` 在专用 X11 会话进行 PyAT-SPI 语义定位与受控动作。完整回归须独占测试桌面，确定自产 PID/XID，不向其他应用发送按键、不得读取或覆盖用户剪贴板；未知剪贴板所有权时守卫与跳过证据必须保留。不通过更改测试断言或权限策略使回归显示成功。

### Windows 到麒麟远程验证

Linux 上直接构建不需要 PowerShell 或 SSH。若在 Windows 开发并使用单独的麒麟 VM，远程管理脚本仍支持原有同步、编译、QtOnly、Real、Full 测试与证据收集。使用普通用户 SSH 登录，目标账号的登录 Shell 必须为 Bash。不关闭主机密钥校验，不设置 root/免密全权 sudo。先在本机 OpenSSH 配置中建立别名（例如 `gpu-test-vm`），配置并核实 `HostName`、`User` 和主机密钥；在一次构建与测试期间保持连接目标不变。

从仓库根目录使用 PowerShell 7.4+：

```powershell
Copy-Item tools/test-env.example.ps1 tools/test-env.local.ps1
# 编辑 tools/test-env.local.ps1，填写实际本地和远端路径后执行
. ./tools/test-env.local.ps1
$runId = 'gpu-test-' + [guid]::NewGuid().ToString('N')
$assetHash = '69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13'
./tools/build.ps1 -RunId $runId
./tools/test.ps1 -RunId $runId -DesktopMode QtOnly -AssetSha256 $assetHash
```

| 环境变量 | 用途 |
| --- | --- |
| `GPU_SSH_HOST` | OpenSSH 主机名或本地 SSH config 别名，连接用户及认证由 SSH 配置决定；也可传 `-SshHost` |
| `GPU_SSH_USER` | 预期远端普通用户名，与 OpenSSH 配置的 `User` 一致；远端操作前核对实际用户名 |
| `GPU_LOCAL_DRIVER_ASSET` | Windows 端合法驱动 ZIP 的绝对路径，与远端文件匹配固定 SHA-256 |
| `GPU_DRIVER_ASSET` | 麒麟 VM 中合法驱动 ZIP 的绝对路径；Linux 本地完整测试也使用它 |
| `GPU_QT_SDK_ROOT` | 可选，指定预先核准、仅可由受信人员维护、与当前测试版本一致的隔离 Qt SDK 根目录；脚本摘要和版本匹配不能证明 SDK 来源可信 |
| `GPU_TEST_DISPLAY` | 可选，本地 X11 DISPLAY，默认 `:0` |
| `GPU_TEST_XAUTHORITY` | 可选，X11 授权文件路径，默认当前普通用户的 `.Xauthority` |
| `GPU_TEST_DBUS_ADDRESS` | 可选，当前普通用户 X11 会话的 D-Bus Unix socket 地址，默认由当前 UID 派生 |

远程运行使用独立 `~/work/gpu-maintenance-tool/runs/<RunId>/`，源码及构建结果的清单绑定、资产摘要和包管理系统基线必须保持一致；重复 RunId、异常或遗留子进程门禁依然拒绝。`QtOnly` 不使用桌面；只有真实独占 X11 会话和所有前置检查满足时才使用 `Real` 或 `Full`。每轮产生的本地 `artifacts/` 仅供验证，不提交。远程脚本仅供开发测试，不是软件安装器或授权部署工具。

## 5. 维护约定

- 遵循 [贡献指南](../CONTRIBUTING.md) 及 `.clang-format`。变更涉及业务或权限边界时先核对调用链、正常/失败路径和回归；避免无关重构。
- 测试只在经授权、可恢复的环境中进行。真实安装、卸载和固件操作需单独满足业务、安全和用户授权条件。开发测试授权不等于产品权限。
- `install-pending` 只允许管理员在确认进程结束、包管理状态和日志一致并完成必要恢复后，按批准流程处理。不要通过重新部署掩盖未知结果。
- 原驱动资源及维护工具独立管理；未经权利人授权不随项目源码公开。不要提交私有配置、真实日志、自动化截图、安装批准文件或秘密。
- 模块接口、构建要求及功能状态变化时同步更新公开文档；尚未实现的内容只记在路线图中。
