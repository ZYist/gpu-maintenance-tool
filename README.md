# GPU Maintenance Tool｜显卡维护工具

面向国产 Linux 桌面操作系统的 GPU 驱动及固件维护工具，长期负责显卡识别、兼容性检测、驱动与固件维护及资源管理。

> 当前工程版本为 **0.1.0**，第一阶段 MVP 核心功能已实现，包含新一轮 GUI 与日志展示优化（本地候选标识 v0.1.1）。处于持续开发及内部体验状态，尚非正式发布产品。最终产品体验确认、实体显卡验证及软件商店审核仍待完成。
>
> 本仓库用于第一阶段源码归档及后续持续开发，不提供正式版本安装包。

## 现有能力

- 检测 Linux 系统及版本、CPU 架构、DEB 软件包架构。仅放行银河麒麟 V10 x86_64/amd64 的安装链路。
- 核对特定型号的本地驱动 ZIP、DEB 元数据、当前及目标组件版本，展示逐组件计划、同版、升级、安装、冲突及风险；不把未识别误报为兼容。
- 复用原安装脚本及原生 APT/DPKG，进行只读预检、依赖分析与计划复核。满足可信部署、资源及确认条件后可执行安装或升级。
- 通过系统 PolicyKit 请求授权，在实际操作前展示完整计划并明确要求用户确认。安装结束核对软件包状态；系统变更阶段不提供强制取消，不自动重启或修复。
- Qt 图形界面提供状态、检测详情、简洁与完整执行日志、日志导出，具备稳定的可访问性标识及只读错误反馈。

## 当前边界

| 平台或功能 | 状态 |
| --- | --- |
| 银河麒麟桌面 V10 SP1、x86_64/amd64 | 在专用 VMware VM 实测编译、运行及软件包安装/升级 |
| 真实 PCIe GPU、驱动加载及图形功能 | 待实体机验证；VM 软件包成功不代表 GPU 正常 |
| UOS 20、ARM64、LoongArch | 部分识别代码已有，安装适配未验证、不开放 |
| 驱动卸载、通用型号识别及选择 | 尚未实现完整 GUI 功能 |
| 固件读取/更新、flashtool、统一资源导入/远程分发 | 待后续开发 |
| DEB 打包、应用商店分发 | 尚未实现 |

现有驱动资源为固定发布目录和预期版本，不是任意 ZIP/DEB 导入器，也不内置资源下载服务。已知限制还包括干净系统部署、真实联网补依赖和真实安装授权异常场景未完整实测。维护系统的权限要求严格，无可信部署时不开放安装。

## 技术栈

Qt 5.12+ Widgets、C++17、CMake 3.16+、Qt Test、Python 3（实测 3.8）、Bash、APT/DPKG、PolicyKit，另有 PyAT-SPI/X11 桌面测试能力。

## 快速体验

在银河麒麟普通用户桌面终端，按 [安装指南](docs/INSTALL.md) 准备构建环境后执行：

```bash
git clone https://github.com/ZYist/gpu-maintenance-tool.git
cd gpu-maintenance-tool
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2 --target gpu-maintenance-tool
./build/gpu-maintenance-tool
```

缺少合法驱动资源时仍可进行系统检测与日志查看，不可实施安装。请勿以 root 启动 GUI。当前没有 DEB 安装包或正式二进制 Release。

## 工程结构

| 路径 | 内容 |
| --- | --- |
| `src/ui/` | 主窗口、界面和日志展示 |
| `src/core/` | 业务任务控制与状态机 |
| `src/backend/driver/` | 驱动预检、进程管理、安装脚本资源配置 |
| `src/platform/` | 系统及架构识别 |
| `tests/` | Qt Test、Python、AT-SPI 用例与 fixture |
| `tools/` | 开发、验证辅助脚本（支持通过环境变量配置测试环境） |
| `install.sh` | 自主开发的驱动安装后端及 GUI 适配 |
| `start-gui.sh` | 普通用户启动入口 |
| `CMakeLists.txt` | CMake 项目及测试注册 |

驱动包、固件、专用工具、内部日志及凭据不随源码分发。完整测试需要合法获取的指定驱动资源及受控测试环境；配置方法见 [开发指南](docs/DEVELOPMENT.md)。

## 文档

**[文档中心](docs/README.md)** 按使用、开发、测试和发布任务导航。了解现有功能请先读[软件需求](docs/REQUIREMENTS.md)，评审改动可对照[总体设计](docs/ARCHITECTURE.md)和[验收标准](docs/ACCEPTANCE.md)。

- [安装、构建及运行](docs/INSTALL.md)
- [用户指南](docs/USER-GUIDE.md)
- [开发指南](docs/DEVELOPMENT.md)
- [变更记录](CHANGELOG.md)
- [协作规范](CONTRIBUTING.md)
- [M1～M7 后续路线图](ROADMAP.md)

本项目暂未选定对外许可证；公开可读不等于授予使用、修改或再分发许可。第三方资源遵循各自权利人的许可。未经授权不得分发。
