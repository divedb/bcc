# frontend 文档索引

> 前端（词法/语法/语义）的 LLVM/clang 对照设计文档。与
> `llvm_comparison/`（中端 opt + 后端 7 个 Phase）互补，覆盖编译器
> 前三分之一。版本基线在各文档头部自声明（默认 `release/23.x`）。

| 文档 | 内容 |
|---|---|
| [`clang-attribute-pipeline.md`](clang-attribute-pipeline.md) | clang `__attribute__` 全链路调研：词法关键字 → `ParseGNUAttributes` 语法与容错 → `ProcessDeclAttributeList` 查表分派 → 未知属性 warn+丢弃（`IgnoredAttr` 官方通道）→ packed/aligned/`#pragma pack` 布局合流 → `Attr.td` 单一事实源与 `__has_attribute` 自洽性；附 bcc 分阶段实施建议（阶段 0 = parse-and-ignore，解锁 sqlite） |
