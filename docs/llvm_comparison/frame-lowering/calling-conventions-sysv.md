# SysV x86-64 调用约定与参数装载（Calling Conventions: System V AMD64）

> 本文档是后端 Phase **B4（栈帧、序言/尾声与调用约定）** 的第二篇主题文档：调用约定
> 是 native 后端**正确性权重最高**的单个组件——一旦 bcc 自己编译一个函数，ABI 决策就
> "全有或全无"地落在 bcc 头上，调用者与被调用者（gcc/glibc 编译的任何代码）必须逐字节
> 一致。本文先把 LLVM 的调用约定 lowering 机制读透（`CCState`/`CCAssignFn` 表驱动、
> `X86ISelLoweringCall.cpp` 的 SDAG 路线、`X86CallLowering` 的 GlobalISel 路线），再
> 以 `machine_codegen.md` §5.3 的既定规约为蓝本，写出 bcc 完整的 SysV 分类器规约、
> 调用点装载序列生成与 varargs 方案，并给出对 gcc/glibc 的 ABI 互操作测试套件。
>
> **基线声明**：LLVM 结论基于 `/home/gc/llvm-project`（24.0.0git，本地构建
> `build/bin/clang-24`），所有路径与行号均已逐条打开核实；bcc 结论基于 `main` 分支
> （`5962468` 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（Phase B4 之二，共 2 篇） |
> | LLVM 参照 | `llvm/include/llvm/CodeGen/CallingConvLower.h`、`llvm/include/llvm/Target/TargetCallingConv.td`、`llvm/include/llvm/IR/CallingConv.h`、`llvm/lib/Target/X86/X86CallingConv.td`、`llvm/lib/Target/X86/X86CallingConv.cpp`、`llvm/lib/Target/X86/X86ISelLoweringCall.cpp`、`llvm/lib/Target/X86/X86ISelLowering.cpp`（`LowerVASTART`）、`llvm/lib/Target/X86/X86InstrCompiler.td`（`ADJCALLSTACK*`/`VASTART_SAVE_XMM_REGS`）、`llvm/include/llvm/CodeGen/GlobalISel/CallLowering.h`、`llvm/lib/Target/X86/GISel/X86CallLowering.cpp`、`llvm/lib/Target/X86/X86MachineFunctionInfo.h`、`clang/lib/CodeGen/Targets/X86.cpp`（SysV 前端分类器） |
> | 依赖 | `../machine-ir/machine-ir-data-model.md`（call 的 reg-mask 操作数、`COPY` 语义）、`prologue-epilogue-and-stack-frame.md`（出栈参数区/寄存器保存区是帧布局的一部分） |
> | 被依赖 | `../mc-layer/asm-printer-and-mcinst.md`（`call` 符号与 `RelType::kPLT32` 重定位）、B3 RA（caller-saved 寄存器掩码的正确性前提）、M2 的 `<stdarg.h>`（`lib/Headers/stdarg.h` 已定义 SysV `va_list` 布局） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

调用约定 lowering 回答两个镜像问题：

1. **调用点（caller 端）**：`f(a, b, s)` 里 `a/b` 进哪个寄存器、聚合 `s` 按字节分类后
   拆到哪一对寄存器、放不下的走栈的哪个槽位、varargs 调用要不要设 `%al`；
   然后把这些值 *搬* 到位置上（`COPY` 到物理寄存器、`store` 到 `[rsp + k]`），
   再发射 `call`。
2. **入口（callee 端）**：把物理寄存器/栈槽里的实参 *搬* 进函数体的虚寄存器
   （或 LLVM -O0 形态：store 到 `%x.addr` alloca）；返回值从 `rax/rdx/xmm0/xmm1`
   读出；varargs 函数还要在 prologue 里倾倒寄存器保存区、发射 `va_start`。

LLVM 把"**值 → 位置**"的分配决策表驱动化（TableGen 写 match 规则，生成 C++ 函数
`CC_X86_64` 等供 `CCState::AnalyzeArguments` 解释），把"**位置 → 指令**"的目标化
（`LowerCall`/`LowerFormalArguments` 生成 `CopyToReg` 链与栈 store）。一个关键且
容易被忽略的事实（本文 §2.3 核实）：**SysV 聚合体的 8 字节分类（eightbyte
classify）不在 LLVM 后端**——它在 clang（`clang/lib/CodeGen/Targets/X86.cpp` 的
`X86_64ABIInfo::classify`），后端的 `CC_X86_64_C` 表只看到已经拆好的标量序列。
bcc 没有前端分类器可用，所以 §3 的分类器是 bcc 必须从零实现的部分，
也是 `machine_codegen.md` §5.3 称之为"the critical spec"的原因。

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件 | 角色（行号已核实） |
|---|---|
| `llvm/include/llvm/CodeGen/CallingConvLower.h` | 通用分配框架：`CCValAssign`（:34，一个"值→位置"分配记录，`LocInfo` 枚举含 `Full/SExt/ZExt/AExt/BCvt/Trunc/Indirect` 等）、`CCAssignFn` 函数指针签名（:157，`bool(unsigned ValNo, MVT ValVT, MVT LocVT, CCValAssign::LocInfo&, ISD::ArgFlagsTy&, CCState&)`）、`CCState`（:171，分配状态机：寄存器已用位图、栈偏移、`AllocateReg`（:333/:352）、`AllocateStack`（:408）、`getAlignedCallFrameSize`（:251）、`AnalyzeArguments`（:268 入参/:297 出参）、`AnalyzeReturn`（:275）、`AnalyzeArgumentsSecondPass`（:520）） |
| `llvm/include/llvm/Target/TargetCallingConv.td` | TableGen 匹配动作库：`CCCustom`（:18）、`CCIfType`（:30）、`CCIfByVal`（:41）、`CCIfConsecutiveRegs`（:71）、`CCIfCC`（:75）、`CCIfSRet`（:92）、`CCAssignToReg`（:118）、`CCAssignToRegWithShadow`（:131） |
| `llvm/include/llvm/IR/CallingConv.h` | IR 侧枚举：`C = 0`（:34）、`X86_64_SysV = 78`（:151） |
| `llvm/lib/Target/X86/X86CallingConv.td` | X86 全部调用约定的 match 规则（§2.3 逐条展示） |
| `llvm/lib/Target/X86/X86CallingConv.cpp` | **存在**（已核实），文件头：*"This file contains the implementation of custom routines for the X86 Calling Convention that aren't done by tablegen."* 自定义函数如 `CC_X86_64_Pointer`（:333，指针零扩展到 64 位）、`CC_X86_64_I128`（:346，i128 要么双寄存器要么整块进栈）、`CC_X86_32_RegCall_Assign2Regs`（:27） |
| `llvm/lib/Target/X86/X86ISelLoweringCall.cpp` | SDAG 路线的 X86 调用 lowering（**24.x 已从 `X86ISelLowering.cpp` 拆出此文件**，已核实）：`CanLowerReturn`（:677）、`LowerReturn`（:789）、`LowerCallResult`（:1156）、`get64BitArgumentGPRs`（:1456）、`get64BitArgumentXMMs`（:1474）、`VarArgsLoweringHelper::createVarArgAreaAndStoreRegisters`（:1546）、`forwardMustTailParameters`（:1659）、`lowerVarArgsParameters`（:1700）、`LowerFormalArguments`（:1714）、`LowerMemOpCallTo`（:1980）、`LowerCall`（:2092） |
| `llvm/lib/Target/X86/X86ISelLowering.cpp` | 仍持有类型/legalize/寻址等主体；varargs 的 `LowerVASTART` 在这里（:27066，经 :35361 的 `ISD::VASTART` 分派） |
| `llvm/lib/Target/X86/X86InstrCompiler.td` | 伪指令：`ADJCALLSTACKDOWN64`（:49）/`ADJCALLSTACKUP64`（:52）——由 `X86callseq_start/end` 选中，`Defs = [RSP, EFLAGS, SSP]`，注释明言 *"implicitly use/def RSP … before prolog-epilog rewriting occurs"*；`VASTART_SAVE_XMM_REGS`（:64，操作数 `GR8:$al, i8mem:$regsavefi`）；`VAARG_64`（:75） |
| `llvm/include/llvm/CodeGen/GlobalISel/CallLowering.h` | GISel 通用基类（§2.4） |
| `llvm/lib/Target/X86/GISel/X86CallLowering.cpp` | GISel X86 实现：`canLowerReturn`（:138）、`lowerReturn`（:147）、`lowerFormalArguments`（:264）、`lowerCall`（:322） |
| `llvm/lib/Target/X86/X86MachineFunctionInfo.h` | 函数级 ABI 状态：`ReturnAddrIndex`（:99）、`VarArgsFrameIndex`（:120）、`RegSaveFrameIndex`（:122，注释 *"X86-64 vararg func register save area"*）、`VarArgsGPOffset`（:124）、`VarArgsFPOffset`（:126）、存取器（:257–267） |
| `clang/lib/CodeGen/Targets/X86.cpp` | SysV 分类器（**前端**）：`class X86_64ABIInfo : public ABIInfo`（:1338）、`enum Class { Integer=0, SSE, SSEUp, X87, X87Up, ComplexX87, NoClass, Memory }`（:1339–1347）、`merge`/`postMerge` 声明（:1359/:1375）、`classify`（:2022）、`classifyReturnType`（:2834）、`classifyArgumentType`（:2967） |

### 2.2 执行流程调用链（SDAG 路线）

调用点从 IR 到 MI 的完整链（每步已核实）：

```text
IR: call i32 @f(i32 %a, double %x, [2 x i64] %s)
 │
 ├─ SelectionDAGBuilder::visitCall → LowerCallTo                 (SelectionDAGBuilder.cpp:3272/:3391/:3622)
 │    └─ 生成 CALLSEQ_START / CALLSEQ_END 节点（出栈参数区记账）
 │         └─ ISel 时选中 X86::ADJCALLSTACKDOWN64/UP64           (X86InstrCompiler.td:49/:52)
 │
 ├─ X86TargetLowering::LowerCall(CLI, InVals)                    (X86ISelLoweringCall.cpp:2092)
 │    ├─ CCState CCInfo(CallConv, isVarArg, MF, ArgLocs, ctx)    (:2139 附近)
 │    ├─ CCInfo.AnalyzeArguments(Outs, CC_X86)                   —— CC_X86 是 let Entry=1 的
 │    │     总分派器（X86CallingConv.td:1131）：is64Bit → CC_X86_64
 │    │     →（CallingConv::X86_64_SysV）→ CC_X86_64_C           (CC_X86_64 在 :1103)
 │    ├─ 对每个 CCValAssign：
 │    │   · 寄存器位置 → RegsToPass.push_back({PReg, Val})
 │    │   · 栈位置     → LowerMemOpCallTo（:1980）→ MemOpChains（store 到 [rsp+k]）
 │    │   · varargs    → NumXMMRegs = CCInfo.getFirstUnallocated(XMMArgRegs) (:2482)
 │    │                  RegsToPass.push_back({X86::AL, Constant(NumXMMRegs)}) (:2485)
 │    ├─ "Build a sequence of copy-to-reg nodes chained together with token
 │    │   chain and glue operands…" → for (Reg,N) in RegsToPass:
 │    │   Chain = DAG.getCopyToReg(Chain, dl, Reg, N, InGlue)    (:2573–2576)
 │    └─ Chain = DAG.getNode(X86ISD::CALL, …)                    (:2764)
 │         └─ ISel/expand 产出真实 CALL64* 指令（reg-mask 隐式使用 caller-saved）
 │
 └─ X86TargetLowering::LowerCallResult                           (:1156)
      ├─ CCInfo.AnalyzeCallResult(Ins, RetCC_X86)                （RetCC_X86:472 → RetCC_X86_64_C:366）
      └─ 对每个 RVLoc：DAG.getCopyFromReg(Chain, dl, VA.getLocReg(), CopyVT, InGlue)
```

入口端（callee）：

```text
Function 降 MachineFunction 时：
 └─ X86TargetLowering::LowerFormalArguments                      (X86ISelLoweringCall.cpp:1714)
      ├─ CCState + AnalyzeArguments(Ins, CC_X86)                 (:1761–1766)
      ├─ 寄存器实参：MF.addLiveIn(PReg) → getCopyFromReg（:1826–1827）→ 存入 vreg/栈对象
      │   （-O0 形态即 bcc 的 %x.addr：store 到 ISel 生成的固定栈对象）
      ├─ sret：InVals[0]（隐藏指针）另存 SRetReturnReg，ret 时一并返回  (:1904)
      ├─ varargs：VarArgsLoweringHelper(FuncInfo,dl,DAG,Subtarget,CallConv,CCInfo)
      │   .lowerVarArgsParameters(Chain, StackSize)              (:1918–1919)
      │   └─ createVarArgAreaAndStoreRegisters（:1546）：
      │       · FuncInfo->setRegSaveFrameIndex(                   :1574/:1585
      │           FrameInfo.CreateStackObject(176, Align(16)…))   —— 保存区是固定栈对象
      │       · FuncInfo->setVarArgsGPOffset/…                    (:1584)
      │       · 发 VASTART_SAVE_XMM_REGS（按 %al 倾倒 XMM）
      ├─ isCalleePop → setBytesToPopOnReturn（SysV 恒 0：caller 清栈）(:1922–1930)
      └─ FuncInfo->setArgumentStackSize(StackSize)               (:1941)
```

`%al` 计数的注释（`X86ISelLoweringCall.cpp:2470–2475`，已核实原文要点）：*"%al is
used as hidden argument to specify the number of SSE registers used. The contents of
%al do not need to match exactly the number of registers, but must be an ubound on
the number of SSE registers used and is in the range 0 - 8 inclusive."*——**上界即可**，
这条宽松性 bcc 直接继承。

### 2.3 算法与数据结构

#### 2.3.1 `CC_X86_64_C`：SysV 参数分配表（`X86CallingConv.td:523`）

真实规则节选（逐行核实，注释为原文）：

```tablegen
def CC_X86_64_C : CallingConv<[
  // Handles byval parameters.
  CCIfByVal<CCPassByVal<8, 8>>,                        // byval：8 字节对齐栈传
  // Promote i1/i8/i16/v1i1 arguments to i32.
  CCIfType<[i1, i8, i16, v1i1], CCPromoteToType<i32>>, // 窄标量升位到 32
  // The 'nest' parameter, if any, is passed in R10.
  CCIfNest<CCAssignToReg<[R10]>>,
  ...
  // Pointers are always passed in full 64-bit registers.
  CCIfPtr<CCCustom<"CC_X86_64_Pointer">>,              // 指针恒 64 位（自定义函数）
  // The first 6 integer arguments are passed in integer registers.
  CCIfType<[i32], CCAssignToReg<[EDI, ESI, EDX, ECX, R8D, R9D]>>,
  CCIfType<[i64], CCAssignToReg<[RDI, RSI, RDX, RCX, R8 , R9 ]>>,   // SysV 六整数
  // The first 8 FP/Vector arguments are passed in XMM registers.
  CCIfType<[f16, f32, f64, f128, v16i8, v8i16, v4i32, v2i64, …],
      CCIfSubtarget<"hasSSE1()",
      CCAssignToReg<[XMM0, XMM1, XMM2, XMM3, XMM4, XMM5, XMM6, XMM7]>>>,  // 八 SSE
  // Integer/FP values get stored in stack slots that are 8 bytes in size and
  // 8-byte aligned if there are no more registers to hold them.
  CCIfType<[i32, i64, f16, f32, f64], CCAssignToStack<8, 8>>,
  // Long doubles get stack slots whose size and alignment depends on the subtarget.
  CCIfType<[f80, f128], CCAssignToStack<0, 0>>,        // 尺寸/对齐随 subtarget
  ...
]>;
```

机制要点：规则**自上而下**匹配第一个命中的动作；寄存器耗尽（`CCState` 位图全占）
自动落到下一条规则，这就是"6 个整数 + 8 个 SSE 用完就走栈"的全部实现——没有
"溢出"专门代码，只有顺序。`CC_X86_64`（:1103）是约定分派器：
`CCIfCC<"CallingConv::X86_64_SysV", CCDelegateTo<CC_X86_64_C>>`，兜底注释
*"Otherwise, drop to normal X86-64 CC"*——LLVM 里"默认 C 约定"就是 SysV
（`CallingConv::C` 在 X86 上等于 `CC_X86_64_C` 的路径）。

#### 2.3.2 返回值：`RetCC_X86Common`（:239）与 `RetCC_X86_64_C`（:366）

```tablegen
def RetCC_X86Common : CallingConv<[
  // Scalar values are returned in AX first, then DX. …（AH/DL 不对称的原文注释）
  CCIfType<[i8] , CCAssignToReg<[AL, DL, CL]>>,
  CCIfType<[i16], CCAssignToReg<[AX, DX, CX]>>,
  CCIfType<[i32], CCAssignToReg<[EAX, EDX, ECX]>>,
  CCIfType<[i64], CCAssignToReg<[RAX, RDX, RCX]>>,   // rax:rdx 双整数
  // Vector types are returned in XMM0 and XMM1, when they fit. …
]>;
def RetCC_X86_64_C : CallingConv<[
  // The X86-64 calling convention always returns FP values in XMM0.
  CCIfType<[f32], CCAssignToReg<[XMM0, XMM1]>>,      // xmm0:xmm1（f64/f128 同）
  CCIfPtr<CCCustom<"CC_X86_64_Pointer">>,
  CCDelegateTo<RetCC_X86Common>
]>;
```

即：整数对 `rax:rdx`、浮点对 `xmm0:xmm1`、混合对 `rax + xmm0`（两个表交叉命中）。
返回值放不下 → `CanLowerReturn`（:677）判 false → IR 层把返回改写为 sret（隐藏
指针）——这是 LLVM 的 "sret demotion" 机制，GlobalISel 侧 `CallLowering.h:480`
同样按 *"lowerFormalArguments when \p F requires the sret demotion"* 描述。

#### 2.3.3 varargs：保存区与 `X86MachineFunctionInfo`

`VarArgsLoweringHelper`（`X86ISelLoweringCall.cpp:1546–1712`）做的事，对应
`X86MachineFunctionInfo` 字段（字段名已逐一核实，**没有 `VarArgsGpSize` 这个名字**）：

| 字段（`X86MachineFunctionInfo.h`） | 语义 |
|---|---|
| `VarArgsFrameIndex`（:120） | varargs 区起始栈对象（溢出参数的落点） |
| `RegSaveFrameIndex`（:122） | **寄存器保存区**：`CreateStackObject(176, Align(16), false)`（`X86ISelLoweringCall.cpp:1585` 附近）——48 字节 GP + 128 字节 XMM |
| `VarArgsGPOffset`（:124） | 保存区内 GP 区起始字节偏移（6 个 GP 之前的 XMM 数 ×16 等，:1584 计算 `ArgGPRs.size()*8 + NumXMMRegs*16` 的相关逻辑） |
| `VarArgsFPOffset`（:126） | FP 区起始偏移 |

XMM 倾倒由 `VASTART_SAVE_XMM_REGS` 伪指令执行（`X86InstrCompiler.td:64`，操作数
`GR8:$al`）——**运行时按 %al 决定倾倒几个**（`%al` 是上界，不能多读但可以少倒）；
`LowerVASTART`（`X86ISelLowering.cpp:27066`）负责构造它，`VAARG_64`（:75）是
`va_arg` 的专用伪指令。

#### 2.3.4 聚合分类发生在前端（关键事实）

LLVM 后端**没有**名为 `CC_X86_64_Classify` 的 SysV 分类函数（本节写作前已 grep
核实不存在）；`GetSixIntegerArguments` 也不存在。真实分工：

- **clang**（`clang/lib/CodeGen/Targets/X86.cpp`）：`X86_64ABIInfo::classify`
  （:2022）实现 psABI §3.2.3 的逐 eightbyte 分类（`Integer/SSE/SSEUp/X87/X87Up/
  ComplexX87/NoClass/Memory`，`merge`/`postMerge` 合并规则），`classifyReturnType`
  （:2834）/`classifyArgumentType`（:2967）把结论变成 `ABIArgInfo`——≤16 字节聚合
  被 coerce 成 `{i64,double}` 之类的 LLVM 类型（每个 eightbyte 一个字段），
  >16 字节变成 `Indirect`（byval 指针 + sret 属性）。
- **LLVM 后端**：`CC_X86_64_C` 只看到拆好的标量序列，`CCIfType` 按类型分配寄存器；
  byval 聚合走 `CCIfByVal<CCPassByVal<8, 8>>` 进栈。

推论：**bcc 的分类器对应的是 clang 的 `X86_64ABIInfo`，不是 LLVM 后端的任何部件**；
LLVM 后端对应的是 bcc 的"装载序列生成"（§3.3）。

#### 2.3.5 ADJCALLSTACK：出栈参数区的显式记账

每个带栈实参的调用在 SDAG 里被 `CALLSEQ_START/END` 包裹，ISel 选中
`ADJCALLSTACKDOWN64/UP64`（`X86InstrCompiler.td:49/:52`，`Defs=[RSP,EFLAGS,SSP]`，
注释：*"Pessimistically assume ADJCALLSTACKDOWN / ADJCALLSTACKUP will become sub /
add which can clobber EFLAGS"*）。PEI 的 `calculateCallFrameInfo` 读它们的立即数
算 `MachineFrameInfo::MaxCallFrameSize`，随后消除这些伪指令（`PrologEpilogInserter.cpp`
的 `PEIImpl::run` 注释：*"Calculate the MaxCallFrameSize value for the function's
frame information. Also eliminates call frame pseudo instructions."*，
`PrologEpilogInserter.cpp:225–227`）。bcc 的对应物见 §3.3 第 5 点。

### 2.4 GlobalISel 路线：机制对照

GISel 把同样的"分配 + 搬运"拆成框架与目标两部分（均已核实）：

```cpp
// llvm/include/llvm/CodeGen/GlobalISel/CallLowering.h（节选，行号已核实）
struct ValueHandler {                       // :244 —— "位置 → 指令"的目标侧
  // "值已分到物理寄存器，处理相应的 COPY（写入或读出）"（注释原文要点）
  virtual void assignValueToReg(Register ValVReg, Register PhysReg,
                                const CCValAssign &VA,
                                ISD::ArgFlagsTy Flags) = 0;
  // "值已分到栈位置，做 load/store（必要时扩展）"
  virtual void assignValueToAddress(Register ValVReg, Register Addr,
                                    LLT MemTy, const MachinePointerInfo &MPO,
                                    const CCValAssign &VA) = 0;
};
struct IncomingValueHandler : ValueHandler;  // :334 —— callee 端
struct OutgoingValueHandler : ValueHandler;  // :351 —— caller 端
bool handleAssignments(Handler, Args, …);    // :426 —— 驱动循环
virtual bool lowerReturn(…);                 // :547
virtual bool lowerFormalArguments(…);        // :579
```

`X86CallLowering`（`llvm/lib/Target/X86/GISel/X86CallLowering.cpp`）实现
`canLowerReturn`（:138）/`lowerReturn`（:147）/`lowerFormalArguments`（:264）/
`lowerCall`（:322），内部仍复用 `CCState` 与同一张 TableGen 生成的 `CC_X86_64_C`
表——**分配决策（哪个值去哪儿）两路线共享，只有搬运指令的构造不同**
（GISel 用 `BuildMI(COPY)` 而非 SDAG 的 `CopyToReg` 链）。bcc 只有一条 MI 路线，
但这个"决策/搬运分离"的形状值得照抄：§4 的 `SysVABI` 就是决策层，
`CallLowering`-lite 就是搬运层。

### 2.5 SysV AMD64 ABI 规约本体（bcc 的基准文档）

以下为 psABI（System V Application Binary Interface AMD64 Architecture Processor
Supplement）中 bcc 需要实现的部分，作为后续所有实现的**规约基线**；每条右侧标注
LLVM 中的落点（均已核实）。

**参数区寄存器**：6 个整数寄存器 `rdi, rsi, rdx, rcx, r8, r9`
（`X86CallingConv.td` `CCAssignToReg<[RDI, RSI, RDX, RCX, R8, R9]>`）；8 个 SSE
寄存器 `xmm0–xmm7`。寄存器用尽后剩余实参从右向左压栈（psABI 语义），栈上每个实参
占 8 字节倍数、8 字节对齐（`CCAssignToStack<8, 8>`）。

**分类算法（≤16 字节聚合与标量）**：
1. 标量：整数/指针 → `INTEGER`；`float/double` → `SSE`；`long double`（x87）→
   bcc 不支持（LLVM 走 `f80` + X87 类，bcc 首期排除，见 §3.2）。
2. 聚合按 8 字节 eightbyte 逐段分类：每段取"字段并类"：
   - 两段类相同 → 该类；
   - 任一段 `MEMORY` → 整体 `MEMORY`；
   - `NO_CLASS` 当 0 处理（`merge`：`NO_CLASS` 与任何类合并得对方）；
   - `INTEGER` 与 `SSE` 合并 → `INTEGER`（`X86_64ABIInfo::merge` 的 psABI 规则）。
3. 聚合 >16 字节（或 eightbyte 数 >2）→ 整体 `MEMORY`。
4. 传寄存器时：`INTEGER` 段占一个 GP 寄存器；`SSE` 段占一个 XMM 寄存器；
   **一个 eightbyte 只能整体给 GP（含低位 SSE-up 拼接的情况按 psABI 处理）**；
   clang 侧由 `postMerge` 收敛 SSE-up 链。

**返回值**：`INTEGER` → `rax`（第二段 `rdx`）；`SSE` → `xmm0`（第二段 `xmm1`）；
混合 → `rax` + `xmm0`；`MEMORY`（>16 字节）→ 调用者分配空间、**隐藏第一实参**
传入指针（`rdi` 被占用），被调用者返回后 `rax` 中**返回同一指针**（psABI §3.2.3）。
LLVM 落点：`RetCC_X86Common`/`RetCC_X86_64_C`；sret 的 `rax` 回传见
`setSRetReturnReg`（`X86ISelLoweringCall.cpp:1904`）。

**varargs**：可变参数表中命名实参按上述规则分配；调用者必须在 `%al` 置
"使用的 SSE 寄存器数"（上界即可，0–8）。被调用者（使用 `va_start` 的）在 prologue
倾倒寄存器保存区：48 字节 GP（`rdi..r9` 依序）+ 128 字节 XMM（`xmm0..7` 依序，
16 字节对齐），共 176 字节。`va_list` 布局（bcc 已在 `lib/Headers/stdarg.h:17–23`
定义，已核实原文）：

```c
typedef struct {
  unsigned int gp_offset;          // 保存区内 GP 游标（字节），初始 = (6−命名GP数)×8
  unsigned int fp_offset;          // 初始 = 48 + (8−命名FP数)×16
  void* overflow_arg_area;         // 指向第一个栈上实参（rbp+16 处）
  void* reg_save_area;             // 指向 176 字节保存区
} __builtin_va_list[1];
```

`va_arg` 取 GP：`gp_offset < 48` 时从 `reg_save_area + gp_offset` 取、`+= 8`，
否则从 `overflow_arg_area` 取、`+= 8`；FP 类似（`fp_offset < 176`，步长 16）。

**栈对齐**：call 指令瞬间 `rsp % 16 == 0`（入口时因返回地址压栈变为 `% 16 == 8`）。
LLVM 落点：`CCAssignToStack<8,8>` + PEI 的 `MaxCallFrameSize` 对齐；帧内部对齐见
`prologue-epilogue-and-stack-frame.md` §3.2。

**Red zone**：psABI 允许叶函数使用 `rsp` 之下 128 字节而不调整 `rsp`。**bcc 决定
不用**（`machine_codegen.md` §5.3 原文："red zone not used (frame-pointer
discipline chosen instead)"）：red zone 只对叶函数安全，而 bcc 无法保证信号处理
路径不触碰该区域，且 bcc 的 prologue 一次性预留整帧，red zone 没有收益。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

- **bcc 的调用经由 LLVM**：`src/codegen/codegen_expr.cc` 对 `CallExpr` 直接
  `builder_.CreateCall(...)`（:925），参数表示是 IR 值；寄存器分配、参数装载、
  `%al` 计数全部由外部 `llc` 完成。聚合按值传参在 IR 层面未拆分（无
  `{i64,double}` coerce 机制），`llc` 路线下这要求 IR 端先做 byval 指针化——即
  bcc 当前对 struct-by-value 并不完整（`machine_codegen.md` §2 已声明，
  详见 `ir.md` §1.4 的结论）。
- **varargs 只有一半**：`lib/Headers/stdarg.h`（已核实，:4–13 注释）定义了与
  glibc 二进制兼容的 SysV `va_list` 布局，但 *"bcc does not yet lower the
  `va_start` / `va_arg` / `va_end` / `va_copy` builtins"*——头文件保证 glibc 的
  `printf` 原型可解析，真正的 varargs 调用尚不能自产。
- **汇编层可用**：`call`/`push`/`pop` 编码已实现（`src/as/encoder.cc:769/:843`），
  `RelType::kPLT32` 等重定位已备（`include/bcc/as/reloc.hh:11–24`）——
  `call f@PLT` 的机器层没有障碍。

### 3.2 取舍

| 决策 | 选择 | 理由（LLVM/clang 对照） |
|---|---|---|
| 分类器形态 | 手写递归类函数（AST 类型 → eightbyte 类），**不做表驱动** | LLVM 的 TableGen 表驱动价值在于数十个调用约定共存；bcc 只有 SysV64 一种（+将来的 `fastcall` 等均不排期）。手写 ~300 行对应 clang `X86_64ABIInfo::classify` 的 bcc 子集 |
| 分类的输入 | **AST 类型**（而非 IR 类型） | 分类需要源级字段布局（union/嵌套/位域），bcc IR 的类型系统按 `codegen_types.cc` 降级后丢信息；clang 同样在源类型上分类（`classify(QualType T, …)`） |
| 产出形态 | 分类结果在 **IR 侧即拆分**：≤16B 聚合在 codegen 时 coerce 成 `{8B×n}` 聚合 IR 类型（clang 同构）；>16B 走 byval 指针 + sret 属性 IR 标志 | 与 clang 一致的分工：IR 之后的世界只见标量序列，机器层无需懂聚合 |
| 位置 | 分类器放 **`src/codegen/`**（IR 侧），装载序列生成放 `src/mi/`（机器侧） | 复刻 §2.4 的"决策/搬运分离"：决策层输出 `CallPlan`，搬运层按 plan 造 MI |
| `long double` | 不支持（sema 诊断） | x87 分类（`X87/X87Up/ComplexX87`）+ f80 栈槽是纯成本；glibc 头文件在无 f80 用法时可正常链接 |
| XMM 倾倒 | varargs 函数 **无条件倾倒全部 6 GP + 8 XMM**（14 条 store，M4 形态） | LLVM 按 `%al` 运行时决定（`VASTART_SAVE_XMM_REGS`），省几条 store 但多一个伪指令与运行时分支；倾倒过量永远安全（多余槽位不被 `va_arg` 读到）。列为后续优化项 |
| `va_start` 落点 | **IR 层展开**：codegen 直接 store 四个字段到 `va_list`；寄存器倾倒由 PEI-lite 按 `FrameInfo` 的保存区对象发射 | bcc IR 已有 alloca/store；不需要 LLVM 的 intrinsic + 伪指令两级机制 |
| sret | >16B 返回：隐藏第一参数 `rdi` + `rax` 回传指针 | psABI §3.2.3 + LLVM `setSRetReturnReg` 同构 |
| 尾调用/tailcall | 不做 | LLVM 的 `IsSibcall`/`FPDiff`/`EmitTailCallStoreRetAddr` 机制链复杂度高，`machine_codegen.md` §3 未列 |
| 16B 调用对齐 | 帧大小整 16 倍数 + 出栈参数区并入整帧 | 见 `prologue-epilogue-and-stack-frame.md` §3.3 难点 3 |

### 3.3 流程与难点

**调用点装载序列**（bcc 版 `LowerCall`）：

```text
EmitCall(f, args):
 1. plan = SysVABI::PlanCall(signature)        —— 每实参得到 ArgPlan：
      { kReg(rdplt类), kXmm, kStack(offset), kSretPtr, kIndirect(byval) }
    （≤16B 聚合已在此前被 IR coerce 成 n 个 8B 标量 → n 个 ArgPlan）
 2. 若 varargs：count = #(SSE 类 ArgPlan)，生成 COPY(al ← count) —— 上界语义同 LLVM
 3. sret/kIndirect：先为返回/实参聚合分配调用者栈对象（或临时），COPY(rdi ← 指针)
 4. 寄存器类：每 plan 生成 COPY(GP/XMM physreg ← 实参 vreg)      ≙ RegsToPass
 5. 栈类：按 offset 生成 store vreg → [rsp + off]               ≙ LowerMemOpCallTo
 6. 出栈参数区：maxCallFrameSize 累加（PEI-lite 汇总后并入帧大小）≙ calculateCallFrameInfo
 7. 发射 CALL（kRegMask = caller-saved 集合，供 RA 保护现场）    ≙ X86ISD::CALL
 8. 返回值：PlanReturn → COPY(rax/rdx/xmm0/xmm1 ← 目标 vreg)；sret 时额外
    COPY(rax ← 返回指针供 IR 使用)
```

**入口装载**（bcc 版 `LowerFormalArguments`）：`MF.addLiveIn` 等价——MBB 入口
live-in 标注 + `COPY(vreg ← physreg)`；栈实参从固定栈对象 load；varargs 函数在
帧布局中登记 176 字节保存区对象与溢出参数区对象（进 `FrameInfo`，由
`prologue-epilogue-and-stack-frame.md` 的 T4.2 布局），PEI-lite 在 prologue 末尾
追加 14 条保存 store；`__builtin_va_start` 在 IR 层生成四条字段 store
（`gp_offset = (6−n_gp)×8`、`fp_offset = 48+(8−n_fp)×16`、
`overflow_arg_area = 帧上"入参区首槽"地址、`reg_save_area = 保存区地址`）——
四个值全部是编译期常量或固定对象地址，无需运行时计算。

难点与对策：

1. **聚合分类的正确性矩阵**：`{i32,double}`（INTEGER+SSE → `rdi`+`xmm0`）、
   `{double,i32}`（SSE+INTEGER → `xmm0`+`rsi`）、`{char,char}`（双 INTEGER 合并
   单 eightbyte → 一个寄存器）、union 交集规则、位域——每条对应一个互操作测试
   （§7.3）。分类器单测直接以 psABI 附录的示例为准。
2. **`%al` 的上界语义**：命名参数含 SSE 时 `al ≥ #sse`；bcc 在 codegen 期静态计数
   即可（LLVM 同为静态计数，:2482）。不把 `%al` 当作精确值读回。
3. **栈实参方向与清理**：SysV caller 清栈（`setBytesToPopOnReturn(0)`，:1930 已核实
   默认分支）——bcc 出栈参数区并入整帧、由 epilogue 一次 `add rsp` 释放，
   不逐 call 清理。
4. **caller-saved 寄存器掩码**：call MI 必须隐式使用全部 caller-saved 寄存器
   （rax/rcx/rdx/rsi/rdi/r8–r11 + xmm0–15），否则 RA 会把跨 call 的值错留在
   这些寄存器里。这是 B3 RA 正确性的前提，也是 LLVM reg-mask 操作数的
   `machine_codegen.md` §4 第 4 点结论。
5. **EFLAGS 活性**：装载序列的 COPY 若在 cmp 与 jcc 之间插入会破坏标志；bcc 按
   `machine_codegen.md` §7 的策略——EFLAGS 只在比较/分支相邻指令间存活，
   装载序列生成在基本块的"非标志区"发射（调度约束，见 B2 文档）。
6. **ABI 所有权切换**：native 路线早期，同一 TU 内 bcc 函数调用 glibc 函数即已
   需要 ABI 正确；切换顺序按 `machine_codegen.md` §7："scalars → aggregates →
   varargs"，每 TU 一把 `-mbackend=` 逃生门。

## 4. 数据结构与 Class API 设计

以下头文件均为**规划**。

```cpp
// include/bcc/abi/sysv_abi.hh   （规划）—— 决策层（≙ clang X86_64ABIInfo + CCState）
#pragma once
#include <cstdint>
#include <vector>

namespace bcc::abi {

/// psABI §3.2.3 分类（≙ clang/lib/CodeGen/Targets/X86.cpp 的 enum Class :1339，
/// bcc 首期不含 x87 三类）。
enum class SysVClass : uint8_t { kNoClass, kInteger, kSse, kSseUp, kMemory };

/// 一个实参（或返回值）的 eightbyte 对分类。
struct Eightbytes { SysVClass lo, hi; };

/// 分类核心：AST 类型 → 类对。>16B 聚合与含不可分类字段返回 kMemory 对。
Eightbytes Classify(const bcc::ast::Type* type);

/// 单个实参/返回值的落点计划（≙ CCValAssign 的 bcc 子集）。
struct ArgPlan {
  enum class Loc : uint8_t { kGpr, kXmm, kStack, kIndirect, kSretPtr };
  Loc     loc;
  uint8_t preg;        // kGpr/kXmm：as::Reg 编码（rdi..r9 / xmm0..7）
  uint8_t vreg;        // 承载值的 IR vreg/MI vreg 编号
  int32_t stack_off;   // kStack：相对调用点 rsp 的正偏移（8 字节槽）
  bool    is_byval;    // kIndirect：调用者复制、传指针
};

/// 一次调用的完整计划（≙ AnalyzeArguments 的 ArgLocs 输出）。
struct CallPlan {
  std::vector<ArgPlan> args;
  std::vector<ArgPlan> returns;              // 1–2 项（rax/rdx/xmm0/xmm1）
  bool        is_varargs;                    // 调用点需置 %al
  uint8_t     xmm_count;                     // %al 的值（上界）
  uint32_t    stack_bytes;                   // Σ 栈实参（已 8 字节对齐）
};

class SysVABI {
 public:
  /// 调用点规划。sig 中的聚合已由 codegen 侧 coerce 成 ≤16B 的 8B×n 标量序列，
  /// 或 >16B 的 byval 标记。
  CallPlan PlanCall(const Signature& sig) const;
  /// 返回值规划；放不下时 returns 为空、需 sret（caller 侧补 kSretPtr 参数）。
  ReturnPlan PlanReturn(const bcc::ast::Type* ret) const;
  /// 入口端：对 formal 参数给出与 PlanCall 一致的落点（同表对称）。
  std::vector<ArgPlan> PlanFormalArguments(const Signature& sig) const;

  /// varargs 保存区常量（psABI §3.5.4）。
  static constexpr uint32_t kGpSaveBytes = 48;    // 6 × 8
  static constexpr uint32_t kFpSaveBytes = 128;   // 8 × 16
  static constexpr uint32_t kRegSaveAreaBytes = kGpSaveBytes + kFpSaveBytes; // 176
};

}  // namespace bcc::abi
```

```cpp
// include/bcc/mi/call_lowering.hh   （规划）—— 搬运层（≙ X86ISelLoweringCall.cpp 的
// LowerCall/LowerFormalArguments 与 GISel ValueHandler 的合体）
#pragma once
#include "bcc/abi/sysv_abi.hh"
#include "bcc/mi/machine_function.hh"

namespace bcc::mi {

/// 函数级 ABI 状态（≙ X86MachineFunctionInfo 的 bcc 子集，字段名对齐已核实的 LLVM
/// 命名：VarArgsFrameIndex/RegSaveFrameIndex/VarArgsGPOffset/VarArgsFPOffset）。
struct MachineFunctionInfo {
  int      sret_return_vreg = -1;      // ≙ SRetReturnReg
  int      var_args_frame_index = -1;  // ≙ VarArgsFrameIndex（溢出参数区对象）
  int      reg_save_frame_index = -1;  // ≙ RegSaveFrameIndex（176B 保存区对象）
  unsigned var_args_gp_offset = 0;     // ≙ VarArgsGPOffset
  unsigned var_args_fp_offset = 0;     // ≙ VarArgsFPOffset
  uint32_t argument_stack_size = 0;    // ≙ setArgumentStackSize
};

/// 把 CallPlan 落成 MI：COPY 链、栈 store、%al、call 与 reg-mask。
void EmitCall(MachineFunction& mf, const bcc::abi::CallPlan& plan,
              const CallSite& site);

/// 入口端：live-in 标注 + COPY(vreg ← physreg)/栈 load；varargs 时登记
/// 保存区/溢出区两个固定栈对象（FrameInfo），返回 MachineFunctionInfo 修正。
void EmitFormalArguments(MachineFunction& mf, const bcc::abi::Signature& sig);

/// PEI-lite 在 prologue 末尾调用：倾倒 6 GP + 8 XMM 到 reg_save_area
/// （无条件形态，见 §3.2；va_start 的字段 store 在 IR 层已生成）。
void EmitRegisterSaveAreaSpill(MachineFunction& mf, int reg_save_fi);

}  // namespace bcc::mi
```

机制对照表（bcc ↔ LLVM）：

| bcc 构件 | LLVM/clang 对应 | 差异 |
|---|---|---|
| `abi::Classify` | `clang X86_64ABIInfo::classify`（Targets/X86.cpp:2022） | bcc 输入是 AST 类型且无 x87 类；规则同源 |
| `abi::SysVABI::PlanCall` | `CCState::AnalyzeArguments` + TableGen `CC_X86_64_C` | bcc 手写分配序（6 GP→8 XMM→栈），无表驱动 |
| `mi::EmitCall` | `X86TargetLowering::LowerCall`（X86ISelLoweringCall.cpp:2092） | 无 CALLSEQ 伪指令（出栈区静态并入帧）；无 tailcall 分支 |
| `mi::EmitFormalArguments` | `LowerFormalArguments`（:1714） | -O0 形态同构：寄存器→vreg（+固定栈对象 store） |
| `MachineFunctionInfo` | `X86MachineFunctionInfo`（X86MachineFunctionInfo.h:99–126） | 字段子集，命名对齐 |
| `EmitRegisterSaveAreaSpill` | `VASTART_SAVE_XMM_REGS` + `LowerVASTART`（X86ISelLowering.cpp:27066） | bcc 无伪指令，直接 store；无条件倾倒 |
| IR `%al` 计数 | `getFirstUnallocated(XMMArgRegs)`（:2482） | 同为静态上界 |

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 |
|---|---|---|
| `include/bcc/abi/sysv_abi.hh` | 新增（规划） | 分类与规划 API（§4） |
| `src/abi/sysv_abi.cc` | 新增（规划） | `Classify`（eightbyte/merge 规则）、`PlanCall`/`PlanReturn`/`PlanFormalArguments` |
| `src/codegen/codegen_expr.cc` | 修改 | `CallExpr`：聚合实参 coerce/复制（≤16B 拆 8B 标量；>16B 复制到临时 + byval）；varargs 调用点计数传递 |
| `src/codegen/codegen_function.cc` | 修改 | sret 返回的隐藏参数与 `rax` 回传；`__builtin_va_start` 的字段 store 展开 |
| `include/bcc/mi/call_lowering.hh` / `src/mi/call_lowering.cc` | 新增（规划） | `EmitCall`/`EmitFormalArguments`/`EmitRegisterSaveAreaSpill`（§4） |
| `src/mi/`（call 选择，随 B0/B1 落地） | 修改 | call MI 携带 caller-saved reg-mask 操作数 |
| `src/mi/pei.cc`（本目录篇一） | 修改 | varargs 函数的 prologue 追加保存区倾倒 |
| `src/sema/` | 修改（可选） | `long double` 显式拒绝诊断（若尚未拒绝） |
| `tests/unittest/abi/sysv_abi_test.cc` | 新增（规划） | §7 分类器单测 |
| `tests/regression/abi/` | 新增（规划） | §7 互操作套件 |

## 6. 命令行选项（Command-Line Options）

| 选项 | 状态 | 作用 |
|---|---|---|
| `-mbackend=native\|llc` | 规划 | 按模块切换路线；`machine_codegen.md` §7 要求**每 TU 逃生门**（ABI 所有权逐构造切换：scalars → aggregates → varargs） |
| `-mbackend=native-no-varargs` | 规划（过渡） | native 路线内禁用 varargs 函数编译（诊断 `err_native_varargs_unsupported`），M4 早期用于缩小爆炸半径 |
| `-mabi-check` | 规划 | 对每个调用点打印 `CallPlan`（寄存器/栈分配明细），供与 `llc -mllvm -debug-only=x86-isel` 或反汇编对照 |
| `-msysv-strict` | 规划 | 对 `long double`、9+ eightbyte 聚合等 bcc 不支持构造报错而非静默降级（默认亦为报错；此选项预留给将来放宽） |
| `-fstack-clash-protection` / `-mtls-dialect=*` | 不实现 | 前者无动态栈（见篇一 §6），后者 TLS 不在 B4 范围 |

## 7. 测试与验证方案（Testing & Verification）

1. **分类器单元测试**（`sysv_abi_test.cc`，规划）：以 psABI §3.2.3 的示例与推导
   规则构造用例表——标量宽度 1/2/4/8、`{i32,double}`、`{double,i32}`、
   `{float,float}`、`{char[9]}`（>8B 单类）、union 交集、嵌套聚合、恰 16B 与 17B
   边界、>16B MEMORY、`long double` 拒绝。断言 `Classify` 与 `PlanCall` 的
   寄存器序。
2. **ABI 互操作套件**（`tests/regression/abi/`，规划）——真正的 ABI 契约是
   **bcc `.o` 必须与 glibc 和 gcc 代码互操作**（`machine_codegen.md` §6 原文）：
   - **双向调用矩阵**：对每条 §2.5 规则构造一对函数，分别 (a) bcc 编译调用者 +
     gcc 编译被调用者，(b) gcc 编译调用者 + bcc 编译被调用者——两个方向都必须
     通过，任何一侧的寄存器/栈偏差都会以返回值错或崩溃暴露；
   - **printf varargs 是酸蚀测试**（保留 `machine_codegen.md` §5.3 原文结论）：
     `printf("%d %f %s %lld\n", …)` 多类型混合、参数横跨寄存器区与栈区、
     `snprintf`/`open`（O_CREAT 变参）等 glibc 真实入口；
   - **聚合矩阵**：1–6 整数寄存器逐一占满、SSE 占用后 INTEGER 继续计数、
     byval >16B 结构含 `struct sockaddr_in` 等真实类型；
   - **sret**：bcc 与 gcc 互调 32 字节结构返回，校验值与 `rax` 回传指针；
   - **varargs 被调用方**：bcc 编译 `vprintf` 封装（`va_start`/`va_arg` 全路径），
     由 gcc 侧调用，读点覆盖寄存器区与溢出区两分支。
3. **自调用矩阵（回归网）**：bcc↔bcc 全规则矩阵跑通执行 oracle，保证分类器无
   "双方对称错误"掩盖——互操作矩阵（§7.2）是破对称的关键，两组并跑。
4. **反汇编差分**：每规则一个最小函数，`objdump` 对比 bcc native 与 `llc -O0`
   的调用序列（寄存器选择应一致，编码允许不同）。
5. **验证器不变量**：call MI 必含 reg-mask；varargs 函数必有保存区对象；
   `%al` COPY 先于 CALL（同块、标志安全区）。
6. **成功标准**：`machine_codegen.md` §6 的 ABI 条目——"a dedicated suite of
   struct-by-value / varargs / mixed-signature call tests exercising every §5.3
   rule, cross-compiled with system gcc"；M4 验收时该套件全绿是 `-mbackend=native`
   打开 corpus 的前置条件。

## 8. 可观测性设计（Observability）

- **`CallPlan` 打印**（`-mabi-check`）：
  `arg0: vreg 5 -> gpr rdi | arg1: vreg 7 -> xmm xmm0 | arg2: stack +8 (byval ptr)`
  ——对齐 LLVM `CCState` dump 的信息面（`llc -mllvm -debug-only=x86-isel` 的
  ArgLocs 列表）。
- **统计**：`NumCallsPlanned`、`NumByvalArgs`、`NumSretReturns`、
  `NumVarargCalls`、`MaxStackBytes`；随 `-mstats` 汇出。
- **反汇编标注**：MIR 文本路径里 `CALL` 行尾注 `; sysv: 3gp 1xmm al=1 stack=8`，
  golden 测试因此可直接覆盖 ABI 决策。
- **失败诊断**：分类器遇到不可支持构造（f80、超大聚合字段）时报
  `err_abi_unsupported`，附类型名与规则编号（对照 §2.5 的条目号）。

## 9. 实施计划与验收标准

| 任务 | 内容 | 依赖 | 预估规模 | 验收 |
|---|---|---|---|---|
| T4.7 | `abi::Classify` + 单测（psABI 示例表） | codegen_types | ~300 行 | 分类矩阵全绿；f80/超限诊断 |
| T4.8 | `PlanCall`/`PlanReturn`/`PlanFormalArguments`（含 sret、byval、%al） | T4.7 | ~250 行 | CallPlan 单测；与 llc ArgLocs 人工比对一致 |
| T4.9 | `EmitCall`/`EmitFormalArguments`（COPY 链、栈 store、reg-mask） | T4.8、B0/B1 call 选择 | ~400 行 | 标量互操作矩阵绿（gcc 混链） |
| T4.10 | 聚合 byval/sret 全路径 + 聚合矩阵 | T4.9 | ~300 行 | 聚合互操作矩阵绿 |
| T4.11 | varargs：调用点 `%al`、保存区对象、PEI 倾倒、`va_start` IR 展开 | T4.9、篇一 T4.2/T4.3 | ~400 行 | printf 酸蚀测试绿；vprintf 被调用方用例绿 |
| T4.12 | `-mabi-check`/统计/golden 标注 + 回归网固化 | T4.11 | ~150 行 | 全套件进 CI；golden 稳定 |

**验收标准（合入 M4）**：§7 的互操作套件（双向矩阵 + printf varargs + sret +
byval）全绿；`machine_codegen.md` §6 M4 条目成立（corpus 经 native 路径零行为
差分、object ≤ 3× `llc -O0`）；`sysv_abi_test.cc` 覆盖 §2.5 每条规约至少一例；
现有 gtest 套件（643 个用例）保持全绿。
