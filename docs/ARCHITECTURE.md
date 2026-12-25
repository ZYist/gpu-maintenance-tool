# 总体方案设计

[文档中心](README.md) · [需求说明](REQUIREMENTS.md) · [详细设计](DETAILED-DESIGN.md)

## 方案范围

M1 是 Qt Widgets 桌面程序。普通用户可以先检查环境和指定的本地驱动包，确认有变更需求后才进入授权安装。受控脚本复用系统 APT、DPKG 完成软件包变更。应用内没有常驻下载服务或固件写入模块。

## 模块与进程边界

```mermaid
flowchart TD
    UI["MainWindow 主窗口"] --> C["DriverController 任务控制"]
    C --> B["DriverBackend 检测与安装条件"]
    B --> S["SystemInfo 与系统查询"]
    B --> P["Python 预检监督进程"]
    P --> Q["内嵌 install.sh --gui-check"]
    Q --> V["只读包查询与 APT 模拟"]
    B -->|符合条件时提供固定命令| C
    C -->|用户发起| K["pkexec 系统认证"]
    K --> H["受控部署的 install.sh --gui"]
    H -->|本次正式计划| C
    C -->|用户确认| H
    H --> T["事务复核及 APT / DPKG"]
    C --> L["LogView 脱敏与导出"]
    C -->|结果及状态| UI
```

| 层次 | 入口 | 职责和边界 |
|---|---|---|
| 应用与视图 | [main.cpp](../src/main.cpp)、[MainWindow.cpp](../src/ui/MainWindow.cpp)、[LogView.cpp](../src/ui/LogView.cpp) | 创建窗口、展示检测数据和操作风险、接受用户选择、导出日志 |
| 任务控制 | [DriverController.cpp](../src/core/DriverController.cpp) | 协调每轮任务，处理重入、取消、协议顺序和最终状态 |
| 系统与后端 | [SystemInfo.h](../src/platform/SystemInfo.h)、[DriverBackend.cpp](../src/backend/driver/DriverBackend.cpp) | 识别目标，调度系统查询，验证预检响应并判断是否可以请求授权 |
| 资源与事务检查 | [preflight.py](../src/backend/driver/preflight.py) | 监督预检、建立资源快照、整理脚本结果，并为受控安装核对依赖、清单和实际事务 |
| 维护执行 | [install.sh](../install.sh) | 查询组件状态、生成 APT 计划、在授权和确认后执行并复核实际结果 |

## 为什么分成两套运行路径

**只读路径**使用 [Qt 资源](../src/backend/driver/preflight.qrc)内嵌的 Python 和 Shell 内容，目标 ZIP 位于程序同级的 `kylin/` 下。预检进程在独立任务目录中工作。普通用户无需为打开窗口、查看信息和预览计划取得管理员权限。

**变更路径**由控制器请求系统认证，启动管理员部署的固定脚本。它独立读取受控资源，重新计算计划，再让用户确认。GUI 中的预览文本、用户目录里的文件和上一次成功记录均不能代替本次授权。部署约束见[安全设计](SECURITY-DESIGN.md)。

两条路径共用脚本的组件分类和 APT 模拟逻辑，降低界面预览与正式操作的偏差。实际执行前仍复查状态，以处理预览后软件包、依赖或锁发生变化的情况。

## 主要设计取舍

| 选择 | 解决的问题 | 维护成本 |
|---|---|---|
| Qt 事件循环与异步子进程 | 长任务期间保留界面响应，分离日志和机器协议 | 必须处理超时、迟到信号和进程树清理 |
| 使用原生 APT 求解依赖 | 复用目标平台已有的软件包策略 | 软件源、索引、系统 APT 版本和实际包状态都会影响结果 |
| 固定一组发布资源和摘要 | 限定 M1 的可执行范围 | 换包需要联动更新多处约束、批准记录和测试 |
| 将正式计划独立于滚动日志 | 用户能核对完整计划，日志截断不影响确认内容 | 需要单独验证计划编码、长度和敏感信息 |
| 测试核心独立编译 | 模拟复杂状态与异常，避免测试注入进入发布程序 | 还要单独验证 Release 启动和参数处理 |

## 演进方向

[路线图](../ROADMAP.md)将真实硬件验证安排在多型号和固件扩展之前。M2 要补充设备匹配和重启后验证，不能从包状态推导 GPU 可用。M3 至 M5 再逐步增加型号规则、固件维护和资源管理。后续资源入口应与高权限执行分离。商店包只分发工具、公司服务器分发资源并保留本地导入，是已规划的分工，具体准入问题见[打包与发布](PACKAGING.md)。
