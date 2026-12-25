# 详细设计说明

[文档中心](README.md) · [总体设计](ARCHITECTURE.md) · [后端协议](BACKEND-PROTOCOL.md)

本文描述 M1 的运行对象、数据流与状态变化。完整字段由协议文档维护，界面操作见 [GUI 设计](GUI-DESIGN.md)。

## 对象与数据

| 对象 | 持有的数据 | 设计约束 |
|---|---|---|
| [SystemInfo::OsRelease](../src/platform/SystemInfo.h) | 名称、原始版本、系统族、错误列表 | 解析和目标判断分开，存在错误时不能放行 |
| [PackageRow](../src/backend/driver/DriverBackend.h) | 包名、当前及目标版本、架构、动作、未安装标志 | 用明确的标志区分未安装与未知，保留各组件自己的版本 |
| [DetectionResult](../src/backend/driver/DriverBackend.h) | 任务号、来源、系统、组件列表、预检对象、原因、恢复标志 | 表格只展示已接受的数据。真实结果不能凭 `ready` 或 `planValid` 自行开放安装 |
| [DriverController](../src/core/DriverController.h) | 当前检测快照、状态、安装进程、协议阶段、确认位及会话恢复标志 | 每次检测或发起安装产生新任务号，控制器拥有后端对象 |
| [LogView](../src/ui/LogView.h) | 各通道的解码状态、待显示记录、保留文本和导出状态 | 当前轮之外的输入丢弃，确认计划独立存储 |

## 一轮检测如何完成

1. [refresh()](../src/core/DriverController.cpp) 检查控制器和后端的忙碌状态，清空旧快照，切换到 `Checking`。进入新一轮后旧计划失效。
2. [check() 和 startQuery()](../src/backend/driver/DriverBackend.cpp) 读取 `/etc/os-release`，依次执行 `uname -m` 与 `dpkg --print-architecture`。系统文件读取上限为 64 KiB，单次架构查询 stdout 上限为 4 KiB。空值、畸形输出、异常退出均记为错误。
3. `SystemInfo::firstTarget()` 通过后启动预检助手。助手使用当轮独立目录生成快照并监督子进程。普通系统查询默认超时 5 秒，产品预检助手预算 120 秒，Qt 侧另给 2.5 秒收尾时间。
4. `finishHelper()` 检查任务目录、回收信号和进程状态，`validateHelper()` 校验消息。回收不明时进入专用恢复逻辑，不能把缓存输出当作有效计划。
5. 后端先发 `result`，再发 `cleared`。控制器只接收当前任务、相同来源的首个有效结果。真实结果若 `match` 不为 `matched`，清空组件和版本摘要。检测取消时不复用此前结果。
6. `complete()` 依次发出结果、状态和清理完成通知。同步通知期间仍拦截重入。存在恢复要求时优先阻断，即使本次检测提示同版也不能掩盖恢复要求。

<a name="components"></a>

## 组件决策

[install.sh](../install.sh) 的 `query_gui_state` 同时核对包名、架构、状态缩写、完整状态和版本。`classify_component` 使用 DPKG 的版本比较规则。下表用于理解 GUI 路径中的常见组合。

| 查询结果 | 组件决策 | 整体影响 |
|---|---|---|
| 未安装或仅残留配置 | 新装 | 纳入本地目标 |
| 已安装且低于目标 | 升级 | 纳入本地目标，继续求解依赖 |
| 正常同版 | 跳过 | 整组同版时结束。混合计划中用精确版本约束保护已有组件 |
| 当前版本高于目标 | 降级 | 阻断整组操作 |
| 已安装且被保留 | 同版可能仍显示一致，其他变更可记冲突 | 保留状态阻断整组操作 |
| 解包后未配置等中间态 | 按状态判断修复或重装需求，仍检查降级 | 若必须整组重装且会改动正常同版组件，则停止 |
| 查询失败、格式或身份异常 | 未知 | 不按未安装处理 |

例如 dev 低于目标、DKMS 与 VAAPI 同版时，仅 dev 需要升级。模拟计划仍须保护另两项。如果其中一项被保留，整组不能直接执行。三项的目标版本见[兼容性矩阵](COMPATIBILITY.md)。

## 从检测到安装

[状态定义](../src/core/DriverController.h)与[转换实现](../src/core/DriverController.cpp)共同决定可用操作。

| 起点 | 事件或条件 | 去向 |
|---|---|---|
| `Idle` 或允许刷新的终态 | 启动检测或用户刷新 | `Checking` |
| `Checking` | 取消、检测异常、缺少条件或要求恢复 | `Blocked` |
| `Checking` | 无恢复要求且预览返回 21 | `UpToDate` |
| `Checking` | 真实后端可生成受控命令 | `Ready` |
| `Ready` | 再次构造命令成功，用户发起安装 | `PreparingInstall` |
| `PreparingInstall` | 完整计划和确认请求按序到达 | `ConfirmingInstall` |
| `ConfirmingInstall` | 用户拒绝，关闭写端并等待退出 | `PreparingInstall`，随后依据退出结果收尾 |
| `ConfirmingInstall` | 用户接受，写入确认并关闭写端 | `RecheckingInstall` |
| `RecheckingInstall` | 收到安装开始标记 | `Installing` |
| 安装流程中 | 子进程退出 | 按[协议终态表](BACKEND-PROTOCOL.md#outcomes)判定 |

模拟后端可展示 `Ready` 界面，但不能提供真实安装命令。按钮启用判断、用户点击发起和后端实际启动之间均需保持条件一致。

## 结果更新与异常收尾

- 成功时将已核验的目标版本写入当前版本，动作置为一致，丢弃旧预检对象。设备运行状态仍待实机核实。
- 正式执行前发现已同版时进入 `NoChanges`，清空旧计划并提示重新检测。普通检测得到的 `UpToDate` 则保留组件行。
- 计划变化、空间不足、包管理器忙等有明确原因的中止分别反馈。无法判定时进入 `InstallUnknown`，确认后出现该状态会设置会话恢复标志。
- 检测助手的取消与回收只针对本轮进程。已确认的真实安装不走检测助手的终止路径。持久恢复记录见[安全设计](SECURITY-DESIGN.md#recovery)。
