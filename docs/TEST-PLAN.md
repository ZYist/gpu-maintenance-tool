# 测试计划

[文档中心](README.md) · [验收标准](ACCEPTANCE.md) · [兼容性矩阵](COMPATIBILITY.md)

## 测试目标与准备

对每次变更确定受影响的需求和运行环境。先检验可重复的检测逻辑及界面，再验证真实资源、系统授权和物理设备。构建与依赖步骤集中在[安装指南](INSTALL.md)，Windows 到麒麟的远程执行方式见[开发指南](DEVELOPMENT.md)。

记录源码提交、构建类型、目标系统及内核、CPU 和 DEB 架构、Qt 版本、资源标识与测试模式。包状态相关测试使用隔离、可恢复的专用环境，开始前记录包状态基线。真实驱动变更另行确认业务授权、资源来源、完整部署和恢复条件。

## 按可用环境选测试

| 条件 | 执行内容 | 能回答的问题 |
|---|---|---|
| 麒麟 VM，普通用户，无专有包 | 构建 Debug、Release，运行下方三套 CTest 和定向 GUI 用例 | 系统查询、任务管理、日志和模拟交互是否符合预期 |
| 同一 VM，具备批准的指定 ZIP | 按安装指南第 5 节准备隔离目录，运行完整七套 CTest | 真实归档与原生只读预检是否工作，负例是否被拒绝 |
| 专用 X11 桌面 | 按开发指南执行桌面回归，检查 [AT-SPI 用例](../tests/test_atspi.py)及跳过原因 | 实际桌面焦点、可访问性与交互是否正确 |
| 已批准的可恢复 VM | 分别验证真实授权取消、拒绝、同版、首次安装、升级和预期依赖变化 | 真实系统事务及错误反馈是否符合批准范围 |
| 配有目标 GPU 的物理机 | 按下文 M2 计划执行 | 重启后设备、模块和图形会话能否正常工作 |

在已完成全部 Debug 测试目标编译的构建目录中，使用普通用户执行无资源回归。命令沿用[现有验证方法](INSTALL.md)。

```bash
ctest --output-on-failure -R '^phase1-(system|backend|log)$'
QT_QPA_PLATFORM=offscreen ./test_gui fakeScenariosAndProvenance isolatedInstallerLifecycle detailsRowsAndFocus mixedVersionsAndActions layoutAndKeyboard
```

完整 `phase1-gui` 包含 `realResourceMatchGui`。该套件与三个 `phase2-*` 套件完整运行时均涉及真实资源。无资源时保留对应缺口。测试用的空目录、真实资源副本和合成输入须隔离。

<a name="scenarios"></a>

## 需求与用例对应关系

表内为已有用例的定位点。点击场景编号可查看对应需求。测试准备、异常注入和期望结果以用例源文件为准，项目判定见[验收表](ACCEPTANCE.md#criteria)。

| 场景 | 输入和操作 | 代表性用例 |
|---|---|---|
| [T01](REQUIREMENTS.md#r01) 平台 | 目标、非目标、未知系统、版本别名、架构矛盾、超限或无效输出 | [系统](../tests/test_system.cpp) `osAliasesAndVersions`、`architecturePairs`，[后端](../tests/test_backend.cpp) `invalidOutputAndTimeout`、`unsupportedSystemAndArchitecture` |
| [T02](REQUIREMENTS.md#r02) 资源 | 缺包、重复候选、替换、非普通文件、元数据错误、仅部分行有效 | [归档](../tests/test_preflight_archive.py) `missingDuplicateWrongPlatform`、`bundleNonRegularAndSwap`、`nativeDebMetadataAndExactSet`、`partialRowsBlocked`，[界面](../tests/test_gui.cpp) `installNeverEnabled` |
| [T03](REQUIREMENTS.md#r03) 组件 | 混合版本、已有同版、保留、降级及重装冲突 | [计划](../tests/test_preflight_plan.py) `componentActionMatrix`、`heldAndDowngradeBlock`、`reinstallAllExplicitTargets`，[界面](../tests/test_gui.cpp) `mixedVersionsAndActions` |
| [T04](REQUIREMENTS.md#r04) 预检 | 原始发布包预览、协议异常、子进程清理、锁与空间观察 | [预检后端](../tests/test_preflight_backend.cpp) `embeddedHelperRealSnapshot`、`helperProtocolAndLifecycle`、`helperProcessTreeReaped`，[计划](../tests/test_preflight_plan.py) `originalInstallerReadOnlyPreview`、`executionConditions` |
| [T05](REQUIREMENTS.md#r05) 确认 | 模拟认证退出、无效计划、用户取消、复核时计划变化 | [界面](../tests/test_gui.cpp) `isolatedInstallerLifecycle`，[计划](../tests/test_preflight_plan.py) `previewProtocol` |
| [T06](REQUIREMENTS.md#r06) 结果 | 正常完成、成功标记后异常、安装中断、刷新后恢复限制 | [界面](../tests/test_gui.cpp) `isolatedInstallerLifecycle`。真实持久化恢复另测 |
| [T07](REQUIREMENTS.md#r07) 日志 | 摘要切换、分块解码、脱敏、容量边界、回看、导出失败 | [日志](../tests/test_log.cpp) `summaryAndFullLog`、`decodeAndRedact`、`boundsAndLongLines`、`roundsAndScroll`、`exportSnapshotsAndFailures` |
| [T08](REQUIREMENTS.md#r08) 界面 | 两种尺寸、键盘导航、详情焦点、文件选择器与重入 | [界面](../tests/test_gui.cpp) `accessibleObjectContract`、`layoutAndKeyboard`、`detailsRowsAndFocus`、`exportDialogReentry` |
| [T09](REQUIREMENTS.md#r09) 隔离 | 重复回调、迟到事件、取消重入、模拟参数和测试资源隔离 | [后端](../tests/test_backend.cpp) `oneTerminalAndLateEvents`、`terminalHandoff`，[界面](../tests/test_gui.cpp) `fakeArgumentPolicy`，[预检后端](../tests/test_preflight_backend.cpp) `backendFixtureIsolation` |

`isolatedInstallerLifecycle` 使用测试后端与替身脚本，覆盖控制器的协议、确认及异常转换。真实 PolicyKit 对话框、系统权限、APT 下载和断电恢复需要另行取证。工具链发生变化时增加 [Windows 工具测试](../tests/test_phase02_tools.py)和 [Linux 工具测试](../tests/test_phase02_native_tools.py)。

## M2 实机计划

1. 记录板卡型号与版本、PCI 标识、系统和内核、现有驱动、模块绑定、显示连接及恢复方式。确认测试机可恢复，具备独立的故障排查入口。
2. 先做只读匹配和不支持场景。未经确认的板卡不得进入实际变更。验证取消和拒绝后系统包状态不变。
3. 按授权范围分别安排首次安装、同版、升级。对照用户确认的目标组件及依赖，检查实际变化。卸载能力实现并获准后单列验证。
4. 在事务结束并核验后安排重启。核对 DKMS 构建、加载模块与目标 PCI 设备的绑定、图形登录和约定显示功能。分别记录软件包结论和硬件结论。
5. 异常恢复先用替身和可恢复环境验证，真机验证需单独设计恢复方案。禁止为制造失败而强制终止真实包事务。

## 执行记录

每条记录包含用例编号、环境、输入、操作、预期、实际结果、状态、证据位置及遗留问题。对失败保留最小复现条件，对跳过记录具体原因。已运行的测试与未执行的场景分开统计。公开仓库只保留适合公开的用例和结论。
