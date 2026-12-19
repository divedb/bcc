# 栈帧与调用约定（B4：Frame Lowering & Calling Conventions）

> 本目录是 bcc 自研 C 编译器后端路线图的 **Phase B4**：寄存器分配（B3）结束后，
> MachineFunction 里的内存引用还挂着抽象 frame index、callee-saved 寄存器还没人保存、
> `call` 的实参还躺在 vreg 里——本阶段负责把这一切落定：**帧布局、prologue/epilogue
> 发射、frame index 全量消除、SysV x86-64 调用约定的完整 lowering**（寄存器/栈分配、
> 聚合按值传递、sret、varargs 寄存器保存区）。这是第一个让 bcc 编译出的代码与其他
> 编译器（gcc/glibc）二进制互操作的阶段：ABI 决策从此全部属于 bcc。
>
> | 项 | 内容 |
> |---|---|
> | 阶段编号 | B4（后端 7 阶段：B0 machine-ir → B1 instruction-selection → B2 instruction-scheduling → B3 register-allocation → **B4 frame-lowering** → B5 machine-optimization → B6 mc-layer） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |
> | LLVM 基线 | `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`）；行号均已逐条核实 |
> | bcc 基线 | `main` 分支（`5962468` 之后） |

---

## 1. 阶段定位与设计目标

**输入**：RA（B3）重写完成的 `MachineFunction`——所有指令操作数已是物理寄存器或
栈引用；溢出槽与"本函数改写了哪些 CSR"由 RA 产生（这是 B4 与 B3 的分工边界：
**RA 分配寄存器，PEI 拥有帧的一切**——LLVM `machine_codegen.md` §4 第 4 点结论，
在 bcc 中原样保留）。

**输出**：

1. **帧布局**：`FrameInfo` 中每个栈对象（局部/溢出/入参/保存区）拿到最终
   `[rbp ± disp]` 偏移，帧大小 16 字节对齐；
2. **prologue/epilogue**：入口 `push rbp; mov rbp,rsp; push CSRs; sub rsp,N`、
   返回点对称恢复；
3. **frame index 消除**：函数内不再存在 FI 操作数（硬不变量，verifier 强制）；
4. **调用约定完整 lowering**：`call` 实参进寄存器/栈、聚合按 8 字节分类传递、
   >16B 走 byval 指针、>16B 返回走 sret（`rdi` 传指针 + `rax` 回传）、varargs
   `%al` 计数与 176 字节寄存器保存区。

**设计目标（承 LLVM PEI 的职责分离）**：`PrologEpilogInserter.cpp` 文件头的两句
自述就是本阶段的宪法——*"This pass must be run after register allocation. After
this pass is executed, it is illegal to construct MO_FrameIndex operands."*

**路线图映射**：本阶段是里程碑 **M4（Native RA-1 + PEI-lite：第一批全 native
翻译单元）** 的后半核心（`../overview/implementation-roadmap.md` §M4）：
"PEI-lite（rbp frames, used-CSR push/pop, FI replacement）、伪指令展开、经 `as/`
的 `EmitObject`"；验收含 **object ≤ 3× `llc -O0`** 与对 corpus 的零行为差分。
其中 varargs/聚合传递部分（`calling-conventions-sysv.md`）按
`machine_codegen.md` §7 的"构造安全序"（scalars → aggregates → varargs）逐级解锁。

### 贯穿示例：一次 `f(s)` 调用的栈帧

设 `struct S { long a; double b; }`（恰 16 字节），调用 `f(s)`、取回返回值：

```text
caller（native，rbp 恒定帧指针）                 callee f（prologue 之后）
  push rbp           ┐ prologue                    [rbp+16]  ← &s 的副本（入参）
  mov  rbp, rsp      │ （篇一 §3.3）               [rbp+8]   ← 返回地址
  push rbx           │ CSR 保存                      rbp ──────── saved rbp 在 [rbp]
  sub  rsp, 48       │ 帧大小 16B 对齐，含出栈参数区
  ...
  ; s 分类：eightbyte0=INTEGER(a)，eightbyte1=SSE(b)
  mov  rdi, s.a      ┐ 实参装载（篇二 §3.3 步骤 4，
  movsd xmm0, s.b    ┘  ≙ LLVM RegsToPass + CopyToReg 链）
  call  f            ← reg-mask 保护 caller-saved；[rsp] 16 字节对齐
  ; 返回：rax（整数）/ xmm0（浮点）—— RetCC_X86Common/RetCC_X86_64_C 的 bcc 等价
  ...
  leave              ┐ epilogue（mov rsp,rbp; pop rbp），
  ret                ┘ CSR 由 pop rbx（或镜像发射）恢复
```

若 `S` 是 32 字节（>16B）：分类器判 `MEMORY`，调用者先复制一份到出栈参数区、
`rdi` 传指针（byval）；若 `S` 作为**返回值**超 16B，则是 sret——隐藏第一实参传
调用者分配的空间指针，`f` 返回时 `rax` 带回同一指针。若 `f` 是
`printf(const char*, ...)` 这类 varargs 函数：调用点先 `COPY al ← #xmm 实参数`
（上界即可），`f` 的 prologue 末尾倾倒 6 GP + 8 XMM 到 176 字节保存区。
这张图的两个视角分别由本目录两篇文档给出。

## 2. 核心算法总览

- **[prologue-epilogue-and-stack-frame.md](prologue-epilogue-and-stack-frame.md)**
  ——PEI-lite：栈对象从 frame index 到 `[rbp ± disp]` 的全过程。对应 LLVM 的
  `PrologEpilogInserter.cpp`（`PEIImpl`/`PEILegacy`，pass ID
  `PrologEpilogCodeInserterID`）+ `X86FrameLowering`：CSR 选择（RA 使用集 ∩
  {rbx, r12–r15}，≙ `determineCalleeSaves` 的 `isPhysRegModified`）、
  `calculateFrameObjectOffsets` 式布局（CSR 区→固定对象→局部对象，全帧 16B 对齐）、
  prologue/epilogue 发射、FI 正向遍历替换。bcc 的剪裁：恒定 rbp（无帧指针消除、
  无 ShrinkWrap）、无动态栈对象（VLA 在 sema 已拒绝）、无 red zone、无 CFI
  （`src/as/parser.cc` 目前将 `.cfi_*` 接受并忽略）。LLVM 侧同时覆盖外围件：
  `RegScavenger`、`ShrinkWrap`、`StackProtector`、`StackColoring` 与
  `StackSlotColoring` 的区分、以及 `TargetPassConfig::addMachinePasses` 中的
  精确管线位置（ShrinkWrap :1039、PEI :1044–1045）。

- **[calling-conventions-sysv.md](calling-conventions-sysv.md)**
  ——SysV x86-64 调用约定规约与两套 LLVM 机制（SDAG 的
  `X86ISelLoweringCall.cpp::LowerCall`/`LowerCallResult`/`LowerFormalArguments` +
  TableGen 表 `CC_X86_64_C`；GlobalISel 的 `X86CallLowering`）以及 SysV 分类器
  **真正所在**——clang 前端 `X86_64ABIInfo::classify`（eightbyte 分类/merge 规则）。
  bcc 设计：手写分类器（AST 类型 → 类对）+ `CallPlan` 决策层 + `EmitCall`/
  `EmitFormalArguments` 搬运层，varargs 采用无条件寄存器倾倒的 M4 形态；
  测试以 gcc/glibc 双向互操作矩阵为主，printf varargs 为酸蚀测试。

## 3. 本目录文档索引

| 文档 | 内容 | 优先级 |
|---|---|---|
| [prologue-epilogue-and-stack-frame.md](prologue-epilogue-and-stack-frame.md) | 栈帧布局、prologue/epilogue、frame index 消除；LLVM PEI 管线全解 + bcc PEI-lite 设计 | P0 |
| [calling-conventions-sysv.md](calling-conventions-sysv.md) | SysV x86-64 调用约定完整规约（分类/寄存器/栈/varargs/sret/对齐）与 bcc 分类器、装载序列设计 | P0 |

## 4. 前置与后继

**前置**：

- [`../machine-ir/machine-ir-data-model.md`](../machine-ir/machine-ir-data-model.md)
  与 [`../machine-ir/machine-pass-pipeline.md`](../machine-ir/machine-pass-pipeline.md)
  ——B4 消费的 `MachineFunction`/`MachineInstr` 数据模型与全管线位置；
- [`../register-allocation/bcc-regalloc-design.md`](../register-allocation/bcc-regalloc-design.md)
  ——**溢出槽（`FrameInfo` 的 `kSpill` 对象）与 CSR 使用集由 RA 产生**；B4 只消费
  RA 的结果，不重算（LLVM 同构：`determineCalleeSaves` 读 RA 后的
  `isPhysRegModified`）。

**后继**：

- [`../machine-optimization/`](../machine-optimization/) ——B5 的 machine peephole
  消费 B4 的 `FrameSetup`/`FrameDestroy` 标志（如 `add rsp` 与 `pop` 的合并机会）；
  可选的 post-RA 调度受 prologue 之后的指令序约束。
- [`../mc-layer/asm-printer-and-mcinst.md`](../mc-layer/asm-printer-and-mcinst.md)
  ——B6 的 AsmPrinter/汇编器消费 B4 写定的最终偏移与 `CALL` 符号
  （`RelType::kPLT32` 等）；CFI/unwind（`.cfi_*`）作为 mc-layer 阶段工作，
  B4 首期不发射。
- [`../mc-layer/object-file-emission.md`](../mc-layer/object-file-emission.md)
  ——`EmitObject` 复用 `as/` 的 `Encoder`/`ElfWriter` 产出 ELF64。
