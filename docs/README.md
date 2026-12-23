# bcc 文档索引

> 本目录收录 bcc 的技术设计文档。完整的文档索引已迁移至
> [`llvm_comparison/README.md`](llvm_comparison/README.md)（含中端优化器 `opt/` 体系
> 与后端各编译阶段 Phase 目录的总索引、依赖图与实施计划），请以该文件为文档体系入口。

| 目录 | 内容 |
|---|---|
| [`llvm_comparison/`](llvm_comparison/README.md) | LLVM 对照技术文档体系：`overview/` 总览与路线图、`opt/` 中端优化器设计文档、7 个后端 Phase 目录（机器 IR 层、指令选择、指令调度、寄存器分配、栈帧与调用约定、机器级优化、MC 层与发射） |
| [`frontend/`](frontend/README.md) | 前端 clang 对照设计文档：`__attribute__` 机制全链路调研（词法/语法/语义/布局四层 + `Attr.td` 单一事实源 + bcc 分阶段实施建议） |
| [`design/`](design/) | 实施设计文档:`attribute.md`(bcc `__attribute__` 支持设计:需求普查/属性分级/写法/架构/分阶段,0–2 期已实施)与 `ir-optimizer.md`(IR 优化器实现计划:LLVM 目录镜像落位 analysis/transforms/{scalar,utils,instcombine,cfg,loop,ipo,vectorize} + Wave 0–6 实施波次与验收门禁) |
| [`diag/`](diag/diagnostic_options.md) | 诊断系统选项设计 |
| [`abi/`](abi/README.md) | bcc 需要遵循的 ABI 规范出处：x86-64 SysV psABI 各章节（分类/传参/返回值/变参）、LLVM LangRef 属性语义、实现参考与范围界定（均含已核对链接） |

其他设计文档：仓库根目录的 [`ir.md`](../ir.md)（AST→IR lowering 与 IR 设计）、
[`TODO.md`](../TODO.md)（IR 的 C 特性覆盖缺口清单）。