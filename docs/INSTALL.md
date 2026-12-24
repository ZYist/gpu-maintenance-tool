# 安装、构建及运行指南

当前版本：0.1.0，MVP 持续开发候选。本文涉及的构建命令已经在现有专用银河麒麟 VM、完整本地源码和既有隔离 Qt SDK 上复验。源码归档不等于正式产品发布。

## 1. 环境要求

| 项目 | 最低条件或当前验证结果 |
| --- | --- |
| 操作系统 | 银河麒麟桌面 V10，实际验证 V10 SP1 |
| CPU 与包架构 | x86_64、amd64；ARM64、LoongArch、UOS 后续适配 |
| 编译器 | C++17，实测 GCC/G++ 9.3.0 |
| 构建工具 | CMake ≥ 3.16，实测 3.16.3，Make 等原生构建工具 |
| Qt | Qt5 ≥ 5.12，Widgets、Test，实测 5.12.12 |
| 预检环境 | `/usr/bin/python3`（实测 3.8.10）、python3-apt、DPKG、APT、Bash、unzip |
| 运行环境 | 普通桌面用户、Qt Widgets/XCB、glibc、libstdc++6 等系统运行库；实测 glibc 2.31 |
| 实际驱动安装 | 另需 PolicyKit 桌面授权代理、经过批准的完整资源与可信部署、可恢复的目标系统 |

必须在实际 Linux 系统或适用 VM 中构建。Windows 是可选源码管理环境，不是当前目标运行平台。离线时可编译及预检已有完整源码、SDK 和资源；安装依赖可能需要已配置的可信 APT 软件源或合法离线依赖。缺依赖不应降低校验要求。

## 2. 获取完整源码

在银河麒麟普通用户终端获取公开源码：

```bash
git clone https://github.com/ZYist/gpu-maintenance-tool.git
cd gpu-maintenance-tool
```

确认仓库根目录至少有 `CMakeLists.txt`、`install.sh`、`src/`、`tests/`、`tools/`、`start-gui.sh`；CMake 将安装脚本摘要绑定到 GUI，并由 QRC 嵌入脚本。公开仓库包含完整的自主安装脚本；不能用空文件或任意脚本替代。

## 3. 安装依赖

先检查本机环境：

```bash
cat /etc/os-release
uname -m
dpkg --print-architecture
g++ --version
cmake --version
apt-cache policy build-essential cmake qtbase5-dev qtbase5-dev-tools
qmake -v
/usr/bin/python3 -I -B -c 'import apt_pkg; print(apt_pkg.VERSION)'
```

麒麟 V10 SP1 当前实际 APT 缓存有 `build-essential`、`cmake`、`qtbase5-dev`、`qtbase5-dev-tools` 的候选包，其中 Qt 开发包候选版本为 5.12.12。以下为系统 SDK 路径的依赖准备命令，由管理员依据实际软件源和授权执行；本次没有安装或升级系统软件包，故不标记干净环境部署通过。

```bash
sudo apt-get install git build-essential cmake qtbase5-dev qtbase5-dev-tools
```

Qt Test 是当前 CMake 配置的必需组件，不只是额外开发工具。运行库通常由系统已安装的桌面或开发包提供，使用发行版现有可信源按缺失情况补充：

```bash
sudo apt-get install libqt5widgets5 libqt5gui5 libqt5core5a libstdc++6 python3 python3-apt bash apt dpkg unzip
```

实际授权安装还需系统 PolicyKit (`policykit-1`) 及正常桌面认证代理。不要为方便而改变软件源、关闭认证或设置免密全权 `sudo`。驱动自身的 DKMS、内核头文件等依赖由当前 APT 计划决定；不能假定所有型号依赖相同。

可选测试依赖：Qt Test 随 Qt 开发环境；`python3-pyatspi`、`at-spi2-core`、`python3-gi`、GTK/GDK、X11/XRes 用于真实桌面；`xdotool`、`wmctrl`、ImageMagick 和会话工具仅用于完整桌面自动化。Windows 远程脚本额外需要 PowerShell 7、SSH/SCP；普通 Linux 构建无需这些工具。

### 已有隔离 Qt SDK（实际验证方案）

若未安装系统开发包，可使用来源可信、与系统 Qt 对应的已解压 SDK。仓库不分发 SDK 或系统 Qt 二进制。先将 `GPU_QT_SDK_ROOT` 指向实际 SDK 根目录，再执行：

```bash
source tools/activate-qt-sdk.sh
qmake -v
```

激活脚本只设置当前 shell 的路径和库环境，不会安装或替换系统库。默认路径是开发环境约定，新机器应指定真实 SDK 路径。普通运行不依赖隔离开发 SDK。

## 4. 原生构建

在完整源码根目录以普通用户执行。可使用前述系统 Qt，或在当前 shell 中先激活合法 SDK。单独创建构建目录，避免污染源码：

```bash
src="$(pwd -P)"
run="$(mktemp -d "$HOME/gpu-maintenance-build.XXXXXX")"
cmake -S "$src" -B "$run/build-debug" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=/usr/bin/c++
cmake --build "$run/build-debug" -j2
(cd "$run/build-debug" && ctest -N)
cmake -S "$src" -B "$run/build-release" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=/usr/bin/c++
cmake --build "$run/build-release" -j2 --target gpu-maintenance-tool
```

产物是 `$run/build-release/gpu-maintenance-tool`；Debug 目录另包含测试程序。不是 `.deb`。目前无 `install`/CPack 打包目标，无正式桌面入口安装规则。不要使用无根据的 `make install` 命令。

## 5. 测试（可选，不改变系统包状态）

没有专有驱动资源时可以验证三个测试套件：

```bash
(cd "$run/build-debug" && ctest --output-on-failure -R '^phase1-(system|backend|log)$')
```

若使用隔离 SDK，激活环境须保留。实际验证 3/3 通过。另可定向测试合成 GUI：

```bash
(cd "$run/build-debug" && QT_QPA_PLATFORM=offscreen ./test_gui fakeScenariosAndProvenance isolatedInstallerLifecycle detailsRowsAndFocus mixedVersionsAndActions layoutAndKeyboard)
```

全量 `ctest --output-on-failure` 共七套，目前部分 suite 要求真实、事先批准的驱动 ZIP、指定摘要及原始资源路径，以及多个相互隔离的 fixture 目录。通过 `GPU_DRIVER_ASSET` 指定合法获取的实际驱动 ZIP 的绝对路径。仅当完整受控环境与真实授权资源已具备，且资源匹配当前构建的固定标识和摘要，才可运行下列完整测试步骤（在同一已激活 SDK 的 Bash 中执行）：

```bash
read -r -p '请输入合法驱动 ZIP 的绝对路径：' GPU_DRIVER_ASSET
export GPU_DRIVER_ASSET
export GPU_PHASE2_ASSET_SHA256=69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13
(
  cd "$run" || exit 1
  mkdir -m 700 assets assets/fake || exit 1
  /usr/bin/python3 -I -B "$src/tools/phase02-assets.py" prepare "$GPU_PHASE2_ASSET_SHA256" || exit 1
  export GPU_PHASE2_REAL_ASSETS="$run/assets/real"
  export GPU_PHASE2_FAKE_ASSETS="$run/assets/fake"
  umask 022
  cd "$run/build-debug" && ctest --output-on-failure
)
```

工具创建两个独立资源副本及空资源负例；合成 DEB 测试需要正常 `umask 022`，父运行目录依然为 0700。不要伪造摘要或跳过断言。若没有完整受控测试环境，应只运行前述有限回归。详细限制见 [开发指南](DEVELOPMENT.md)。

最近一次本地快照原生 Debug 测试 7/7 通过，含实际只读资源预检和模拟事务；原生 Release 产品编译通过。无资源环境只承诺上述有限回归，不宣称全量通过。

## 6. 外部资源准备

当前不分发驱动 ZIP / DEB、固件 BIN / ROM、专有 flashtool 或其他闭源组件。

- 驱动包须由设备供应商或有权发放的负责人合法提供、按型号/系统/架构及可信发布摘要核对。当前麒麟 amd64 构建要求 `JM9_1.7.4-driver-kos-desktop-release-x86_64.zip`（7,188,231 字节，SHA-256 `69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13`）；不是任意 ZIP/DEB 导入器。自行取得合法资源后用 `sha256sum` 核对，不因摘要匹配就推定来源可信。
- 将对应驱动 ZIP 放入**可执行文件同级的 `kylin/` 子目录**（不是随意放在源码或工作目录）。GUI 按程序目录定位，先预检；无资源时安全阻断。
- 只读检测不需要 root；实际驱动安装需管理员完成 `/usr/local/share/gpu-maintenance/` 固定可信部署，包括对应 `install.sh`、`preflight.py` 及 `kylin/` 下的受控资源，限制属主及权限，另外要求经过审查批准的 `install-approved.sha256`，且不存在未确认完成的事务。由获准管理员提供完整部署，不能自行生成批准文件、覆盖保护标记或从用户可写目录直接提权运行。
- 固件、flashtool、远程资源服务器及统一资源导入均尚未实现，不需要准备或使用。其计划见 [路线图](../ROADMAP.md)。

## 7. 启动与基本验证

在正常登录的银河麒麟桌面，以普通用户一次性执行：

```bash
cp "$src/start-gui.sh" "$run/build-release/"
env -u LD_LIBRARY_PATH -u QT_PLUGIN_PATH ldd "$run/build-release/gpu-maintenance-tool"
env -u LD_LIBRARY_PATH -u QT_PLUGIN_PATH bash "$run/build-release/start-gui.sh"
```

也可直接启动 `"$run/build-release/gpu-maintenance-tool"`。`start-gui.sh` 只检查当前 OS、架构、运行库，再启动同目录程序；不是驱动安装脚本。预期出现「显卡维护工具 v0.1.0」窗口，自动检测系统架构、资源及组件。缺包时必须提示并禁用安装；可刷新、查看详情、展开日志、切换完整/简洁日志及导出。退出时正常关闭窗口即可。

目前没有正式 `.desktop` 桌面入口。使用文件管理器进入自行构建的目录并运行程序或通过桌面终端启动；不要把管理员权限作为启动前置。日志由 GUI 中「导出日志」保存到指定普通用户目录，导出的是脱敏后的完整日志。

本次在现有 VM、无驱动资源的 Release 构建目录完成一次 offscreen 启动，程序连续运行 8 秒并由超时工具结束（124），未发现启动缺库，DPKG 状态不变、audit 无异常；这不是新的真实桌面视觉验收。此前与当前源码摘要匹配的 Release 候选已在真实 X11 桌面启动、检测和导出。

## 8. 卸载及常见问题

本软件当前没有系统级安装包。停止 GUI 后可删除自己创建的源码构建目录及个人日志；如果管理员曾部署可信组件，由管理员确认没有未完成事务后按受控部署方案移除。不要直接清理 `/usr/local/share/gpu-maintenance/` 的恢复记录。**删除本软件不会自动卸载显卡驱动**，目前尚无通用 GUI 驱动卸载能力。

| 问题 | 排查 |
| --- | --- |
| CMake 找不到 Qt5 | 确认 Qt Widgets/Test 开发包安装或已激活可信 SDK；清除自己的旧缓存或新建构建目录 |
| CMake/QRC 找不到 install.sh | 检查是否完整检出仓库及文件是否被误删；不得伪造文件 |
| Qt 动态库或 xcb 插件问题 | `ldd` 检查缺库，核实系统 Qt 和桌面会话；不要混用不兼容 SDK、复制系统库或放宽 X11 权限 |
| 平台不匹配 | 检查 `/etc/os-release`、`uname -m`、`dpkg --print-architecture`，目前仅目标麒麟 V10 x86_64/amd64 |
| 安装禁用 | 查看详情、资源位置、当前与目标版本、可信部署、授权及未完成事务；相同版本无需安装 |
| 包管理器忙、空间或依赖异常 | 等原生包管理操作自然结束，释放合法可清理空间，使用可信源，不删除锁文件、不强制重试 |
| 安装结果未知 | 导出 GUI 日志，管理员检查原生 APT/DPKG 日志及 `dpkg --audit`、`apt-get check`；产品不会自动回退 |

公开提交故障报告前请清理个人路径、内部地址、资源标识及凭据；不要上传真实驱动资源、授权文件或原始日志。
