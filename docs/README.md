# bcc 文档索引

> 本目录收录 bcc 的技术设计文档。完整的文档索引已迁移至
> [`llvm_comparison/README.md`](llvm_comparison/README.md)（含中端优化器 `opt/` 体系
> 与后端各编译阶段 Phase 目录的总索引、依赖图与实施计划），请以该文件为文档体系入口。

| 目录 | 内容 |
|---|---|
| [`llvm_comparison/`](llvm_comparison/README.md) | LLVM 对照技术文档体系：`overview/` 总览与路线图、`opt/` 中端优化器设计文档、7 个后端 Phase 目录（机器 IR 层、指令选择、指令调度、寄存器分配、栈帧与调用约定、机器级优化、MC 层与发射） |
| [`diag/`](diag/diagnostic_options.md) | 诊断系统选项设计 |

其他设计文档：仓库根目录的 [`ir.md`](../ir.md)（AST→IR lowering 与 IR 设计）、
[`TODO.md`](../TODO.md)（IR 的 C 特性覆盖缺口清单）。