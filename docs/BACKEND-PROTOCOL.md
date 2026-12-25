# 后端与进程协议

[文档中心](README.md) · [详细设计](DETAILED-DESIGN.md) · [安全设计](SECURITY-DESIGN.md)

M1 通过本地进程通信。定位异常时先确定进程、阶段和通道。三个接口的退出码含义各自独立，下文以 GUI 路径为准。

| 接口 | 生产端 → 消费端 | 结果载体 |
|---|---|---|
| 组件预览 | [install.sh](../install.sh) 的 `--gui-check` → [preflight.py](../src/backend/driver/preflight.py) | 行事件与脚本退出码 |
| 预检响应 | Python 助手 → [DriverBackend](../src/backend/driver/DriverBackend.cpp) | 单行 JSON、监督进程的回收消息及退出码 |
| 正式安装 | 系统授权后的 `install.sh --gui` ↔ [DriverController](../src/core/DriverController.cpp) | stdout 事件、stdin 确认、stderr 日志及退出状态 |

<a name="preview"></a>

## 1. 组件预览

`script_preview()` 将只读快照、任务目录和三个预建文件的描述符传给内嵌脚本。脚本保留原 stdout 为 fd 3，普通诊断转向 stderr。`parse_preview()` 按 UTF-8 和换行边界解析。有变更且模拟成功时，事件按下列顺序到达。

```text
GPU_GUI_ZIP_CHECKED_V1
GPU_GUI_ROW_V1    <组件一的 12 个字段>
GPU_GUI_ROW_V1    <组件二的 12 个字段>
GPU_GUI_ROW_V1    <组件三的 12 个字段>
GPU_GUI_DEB_CHECKED_V1
GPU_GUI_PLAN_V1 <Base64>
GPU_GUI_PREVIEW_COMPLETE_V1
```

上图为顺序示意。行标记与各组件字段实际用 TAB 分隔，计划标记与 Base64 之间用一个空格。组件顺序按收到的记录展示，名称不得重复。

| 字段位置 | 内容 | 转换 |
|---|---|---|
| 1–3 | `name`、`target`、`architecture` | 包名、目标版本、架构 |
| 4–7 | `size`、`sha256`、`installedSize`、`dataSize` | DEB 字节数、摘要、Installed-Size 数值（KiB）、数据大小（字节） |
| 8–9 | `current`、`state` | 当前版本、原生包状态的归类 |
| 10–12 | `held`、`action`、`requiresReinstall` | 两个标志由 0/1 转成布尔值，中文动作转为协议枚举 |

`state` 取 `absent`、`residual`、`installed`、`partial`、`unknown`。动作按新装、升级、修复、重装、跳过、降级、冲突、未知依次映射到 `install`、`upgrade`、`repair`、`reinstall`、`unchanged`、`downgrade`、`conflict`、`unknown`。枚举表示检测结果，可执行性还受整组条件限制。

| `previewRc` | 含义 |
|---|---|
| 0 | 完整模拟计划和预览结束事件齐全，至少一项变更 |
| 21 | 三个组件均同版且未保留，止于组件检查，无计划和预览结束事件 |
| 1 | 脚本阻断，可能已取得部分组件信息，不产生可确认计划 |
| -1 | 响应中没有可用的脚本预览结果，此值由助手填充 |

## 2. 预检响应

Qt 以 `python3 -I -B -c` 启动内嵌助手，按序传入资源根、任务目录名、任务号、系统族、版本、规范 CPU、DEB 架构、超时毫秒数和父进程 PID。产品响应只允许一个 UTF-8 JSON 对象及一个结尾 LF。拒绝 CR、额外行、重复键以及字段集合不符。stdout 上限 256 KiB，stderr 上限 64 KiB。

| 顶层字段 | V1 契约 |
|---|---|
| `protocol`、`taskId`、`system` | 数字 1、当前任务号的十进制字符串、与请求一致的四元数组（系统族、版本、CPU、DEB 架构） |
| `status`、`planValid`、`identity` | 分别固定为 `blocked`、`false`、`null`。助手只提供资料，授权资格由后端另判 |
| `code` | 与助手进程退出码对应，见下表 |
| `resource`、`match`、`trust` | 匹配时资源对象包含 `path`、`size`、`sha256`、`fileIdentity`，并取 `matched` 和 `unverified`。未匹配时资源为空值，另两项为 `notChecked` |
| `zip`、`deb` | 各自取 `checked`、`rejected`、`notChecked`，必须与检查进度和 `code` 一致 |
| `rows`、`reinstallAll` | 上述组件字段组成的对象数组。完整时恰好三项。整组标志等于任一行需要重装 |
| `preview`、`previewRc` | 预览解码后的文本与脚本结果。仅 `previewRc=0` 时允许非空计划 |
| `risks` | 固定含 `network`、`dependencies`、`locks`、`space` 四项 |

`fileIdentity` 为五个十进制字符串，顺序为设备号、inode、大小、mtime 纳秒、ctime 纳秒。助手检查快照身份，Qt 再核对路径、大小、摘要和身份字段格式。完整检查要求组件集合与[目标矩阵](COMPATIBILITY.md)一致。单个数据区上限 128 MiB，整组上限 256 MiB，DEB 文件合计上限 32 MiB。

组件检查完整时，`dependencies` 依据 `previewRc` 取 `simulated`、`noChanges` 或 `blocked`。`locks` 取 `observedFree`、`busy` 或 `unknown`。`space` 取 `targetEstimateOnly`、`insufficient`、`noTargetChanges` 或 `unknown`。检查未完成时锁与依赖为 `notChecked`，空间只报告 `snapshotChecked` 或 `notChecked`。`network` 保持 `notChecked`。

以下映射适用于返回了完整 JSON 的工作进程。助手在启动或监督阶段异常退出时可能没有有效 JSON，此时不依据退出码还原组件结果。

| 助手退出码 | 对应 `code` |
|---|---|
| 10 | `platform` |
| 11 | `resource`、`zip`、`deb` |
| 12 | `notChecked` 或 `space` |
| 13、15、18 | 依次为 `busy`、`cancelled`、`changed` |
| 19、20 | 依次为 `unknown`、`protocol` |

**判读示例**　助手退出 12，`code=notChecked`、`deb=checked`、`previewRc=21`，表示检查完成且同版。此时结合恢复状态判断能否显示 `UpToDate`。若 `code=space`，应提示预检临时空间不足或无法核实。不能仅凭数字 12 推断原因。

stderr 承载可选的 `PREFLIGHT_ACTIVE <任务号> <设备号> <inode>` 和 `PREFLIGHT_REAPED <任务号>`。Qt 在任务目录已消失、回收确认有效、未取消、正常退出且协议一致时采信结果。退出 125 或回收状态异常时按监督进程异常处理。

## 3. 正式安装

```mermaid
sequenceDiagram
    participant U as 用户
    participant C as Qt 控制器
    participant S as 授权后的脚本
    participant A as APT 与 DPKG
    U->>C: 开始安装
    C->>S: 通过 pkexec 请求系统认证并启动受控脚本
    S->>A: 查询并模拟
    A-->>S: 组件及依赖计划
    S-->>C: GPU_GUI_PLAN_V1 + Base64
    S-->>C: GPU_GUI_CONFIRM_V1
    C-->>U: 展示完整正式计划
    alt 取消
        U->>C: 拒绝计划
        C->>S: 关闭写端
        S-->>C: 退出 15
    else 确认
        U->>C: 确认并安装
        C->>S: 写入 y 和 LF 后关闭写端
        S->>S: 复查条件和计划，保存未完成标记
        S-->>C: GPU_GUI_INSTALLING_V1
        S->>A: 提交并核对事务
        A-->>S: 安装结果
        S->>S: 复验包与依赖并清理
        S-->>C: GPU_GUI_SUCCESS_V1 后正常退出 0
    end
```

图中确认分支展示成功路径。完整计划为规范 Base64 编码的 UTF-8 文本，解码后最多 131072 字节。空白计划、异常控制字符、疑似认证信息均拒绝。控制器未消费的协议缓冲超过 180000 字节时判错。只有收到合法计划和确认请求才可以写入确认。日志文本不参与成功判定。

<a name="outcomes"></a>

## 4. 正式安装终态

控制器阶段 0 表示尚未收到有效确认请求，1 表示已收到请求，2 表示安装开始，3 表示收到成功事件。阶段 1 必须再区分用户是否已确认。除末行外均要求协议有效、缓冲无残留、正常退出。

| 条件 | 结果 |
|---|---|
| 已确认，阶段 3，退出 0 | `InstallSucceeded` |
| 未确认，阶段 0，退出 21 | `NoChanges` |
| 未确认，退出 15，或未确认且阶段 0 退出 126 | `InstallCancelled` |
| 未确认，其余非零退出 | `InstallFailed` |
| 已确认，阶段 1，退出 18 | `PlanChanged` |
| 已确认，阶段 1，退出 12、13、19 | 依次为 `InstallSpaceInsufficient`、`InstallBusy`、`InstallConditionsUnknown` |
| 其他组合、崩溃、事件乱序或协议错误 | `InstallUnknown`，已确认时设置会话恢复标志 |

修改事件、字段或返回码时同步核对脚本、Python 解析器、Qt 校验器、控制器和[测试计划](TEST-PLAN.md)。特别检查截断、重复消息和成功标记之后的异常退出。
