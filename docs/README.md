# 显卡维护工具文档中心

[项目首页](../README.md) · [版本记录](../CHANGELOG.md) · [开发路线图](../ROADMAP.md)

本套文档描述工程版本 **0.1.0**，实现依据为 [M1 归档 1e19299](https://github.com/ZYist/gpu-maintenance-tool/commit/1e19299c4c641cbc495cccb142fde9b49fdbe9a8)。`v0.1.1` 是本地 GUI 候选标识。首次接触项目，可以先在没有驱动资源的环境中构建，熟悉只读检测、详情和日志。

## 从任务开始

| 我想做什么 | 阅读顺序 | 预期结果 |
|---|---|---|
| 在麒麟上运行工具 | [兼容性](COMPATIBILITY.md) → [安装指南](INSTALL.md) → [用户手册](USER-GUIDE.md) | 确认运行环境、资源要求及可用操作 |
| 判断功能是否已经交付 | [需求说明](REQUIREMENTS.md) → [验收标准](ACCEPTANCE.md) → [变更记录](../CHANGELOG.md) | 区分功能、验收条件和既有证据 |
| 开发功能或修复缺陷 | [总体设计](ARCHITECTURE.md) → [详细设计](DETAILED-DESIGN.md) → [开发指南](DEVELOPMENT.md) | 找到负责的模块、数据及测试入口 |
| 调整界面、交互或日志 | [GUI 设计](GUI-DESIGN.md) → [测试计划](TEST-PLAN.md) | 核对控件状态、可访问性、导出和回归范围 |
| 改动预检、授权或安装 | [后端协议](BACKEND-PROTOCOL.md) → [安全设计](SECURITY-DESIGN.md) → [验收标准](ACCEPTANCE.md) | 对照进程边界、确认条件和异常终态 |
| 准备实机测试或适配新型号 | [兼容性](COMPATIBILITY.md) → [测试计划](TEST-PLAN.md) → [路线图](../ROADMAP.md) | 列出硬件、环境、操作授权与证据缺口 |
| 准备应用打包和上架 | [打包与发布](PACKAGING.md) → [安全设计](SECURITY-DESIGN.md) → [兼容性](COMPATIBILITY.md) | 分清现有交付物、内部检查和平台待确认事项 |

## 文档分工

- **需求与规划**　[需求说明](REQUIREMENTS.md)记载 M1 可观察行为和范围。[路线图](../ROADMAP.md)维护后续里程碑，排期与优先级以此为准。
- **设计与实现**　[总体设计](ARCHITECTURE.md)说明模块关系和取舍。[详细设计](DETAILED-DESIGN.md)说明对象、状态和异常处理。[GUI 设计](GUI-DESIGN.md)、[后端协议](BACKEND-PROTOCOL.md)、[安全设计](SECURITY-DESIGN.md)分别维护各自的交互和接口约束。
- **验证与发布**　[测试计划](TEST-PLAN.md)说明在哪测、如何测。[验收标准](ACCEPTANCE.md)列出判定条件。[兼容性矩阵](COMPATIBILITY.md)限定环境和结论。[打包与发布](PACKAGING.md)维护分发方案和待确认项。
- **协作与操作**　提交前阅读[贡献指南](../CONTRIBUTING.md)。自动化代理还需遵循 [AGENTS.md](../AGENTS.md)。构建命令、操作步骤和远程回归配置分别维护在[安装指南](INSTALL.md)、[用户手册](USER-GUIDE.md)和[开发指南](DEVELOPMENT.md)。

## 如何跟踪一次行为变更

使用相同的数字关联需求、测试场景和验收条目。例如，修改“同版不安装”时，先查 [R03](REQUIREMENTS.md#r03)，再看[组件决策](DETAILED-DESIGN.md#components)与[返回码](BACKEND-PROTOCOL.md#preview)，用 [T03](TEST-PLAN.md#scenarios) 选择测试，按 [A03](ACCEPTANCE.md#criteria) 判定结果。

| 状态 | 维护方式 |
|---|---|
| 已实现 | 按具体版本的源码和可观察行为描述，验证范围另记 |
| 已规划 | 链接到路线图，标出实现和验证的前提 |
| 待确认 | 写明缺少的决定或证据及其影响，不列为已支持功能 |

变更功能时一起检查对应需求、设计、测试和验收条目。仅改措辞时保持原有编号。更新支持范围时注明环境和证据来源。公开文档只保存可公开的结论和复现条件，原始日志、审批材料及专有资源由授权环境保管。
