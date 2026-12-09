# 20261209-10 Coreutils ls/cat/expr/dd 的 intrinsic 与 RCX/RDX/R11/RDI clobber 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`ls`（O2/O3/Os）、`cat`（Os）、`expr`（Os）、`dd`（O3/Os）中残留的 `RCX`、`RDX`、`R11`、`RDI` `.clobber_read`（大量终结于 `intrinsic` 与 `store`）
- **受影响范围**：主要分布在以下 case（扣除前述公共类后的主要剩余）：
  - `gcc13/Os/cat`：`RCX=5`（`intrinsic=3, store=3`）
  - `gcc13/Os/expr`：`RDX=4`（`intrinsic=4`）
  - `gcc13/O3/dd`：`RDX=4`（`address/control/external/store=4`）
  - `gcc13/Os/dd`：`RCX=10`（`intrinsic=8`）
  - `gcc13/O2/ls`、`O3/ls`、`Os/ls`：`RCX`、`R11`、`RDI`（`intrinsic=7/6/18`）
- **建议分支名**：`fix/ls-cat-expr-dd-clobber-reads`

## 1. 问题现象与关键指标

代表性最小 case `gcc13/Os/cat` 与 `gcc13/Os/expr` 的 `audit.txt`：
```text
# Os/cat
Native register read audit: reads=6 entry=3 range_entry=3 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=3 store=3
  units: RCX=5 RSP=1

# Os/expr
Native register read audit: reads=5 entry=1 range_entry=4 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=4 store=1
  units: RDX=4 RSP=1
```

代表性残留读：
- `Os/cat`：`main:%RCX.clobber_read2327`（`notdec.partial_read.i64.i24(@RCX, 8)`）、`FUN_3c96:%RCX.clobber_read`
- `Os/expr`：`FUN_515b:%RDX.clobber_read1`、`FUN_515b:%RDX.clobber_read`
- `O2/ls`：`main:%RCX.clobber_read4518`、`FUN_8c20:%RDI.clobber_read`
- `O3/dd`：`main:%RDX.clobber_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT_CAT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/cat/out.ll
OUT_EXPR=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/expr/out.ll

# 1. 查看审计与追踪
"$TOOL" "$OUT_CAT" --register-read-audit --register-read-trace 'main:%RCX.clobber_read2327'
"$TOOL" "$OUT_EXPR" --register-read-audit --register-read-trace 'FUN_515b:%RDX.clobber_read1'

# 2. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cat,expr \
  --run-id repro-cat-expr-clobber --jobs 2 --start-stage local-register-ssa
```


## 3. Reviewer 根因分析与最新基线（`a33edc0`）

### 3.1 `a33edc0` 复测基线（使用 `--start-stage stack-frame-rewrite --config /sn640/NotDec-bin2llvm-Bench/configs/default-pipeline.json`）

在 `b1dc360` 建档之后，`main` 上已合入 `35ebbaf`、`1ef96f0` 与 `a33edc0`。其中 `a33edc0` 在 `NativeRegisterInterfaceRewrite::functionReferencesGlobal` 中忽略了未擦除的 `call_in/call_out/exit` 边界节点与无未覆盖 `EntryObserved` 位的 `entry` 节点，已顺带清除了 `Os/expr`（`RDX: 4 -> 0`）、`Os/cat`（`intrinsic: 3 -> 0`）、`Os/dd`（`intrinsic: 8 -> 0`）、`O2/ls`（`intrinsic: 7 -> 0`）与 `O3/ls`（`intrinsic: 6 -> 0`）中的大量 `intrinsic` 残留读。

在当前 `a33edc0` 基线上，本日志涉及的 7 个 case 仍有如下残留读：

| Case | `a33edc0` reads | units | 归因拆解 |
|---|---:|---|---|
| `gcc13/Os/cat` | 3 | `RCX=2 RSP=1` | `RCX=2`（`FUN_3c75`/`FUN_3c96`）为 `main` 调用变参 `version_etc`（`FUN_3de0`）前 GCC `-Os` 对齐 `push %rcx` 补位槽（归属 `NativeStackPadSlot` / 变参补位类，见 `20261209-09`）；`RSP=1` 归属 `20261209-04` |
| `gcc13/Os/expr` | 1 | `RSP=1` | 全部 4 条 `RDX` 读已在 `a33edc0` 清零 |
| `gcc13/O3/dd` | 5 | `RDX=4 RSP=1` | **`RDX=4`（`main`）：根因 B**——`bb_30f8` 中 `error(1, cond ? EOVERFLOW : 0, ...)` 因 `cmove` 拆出小菱形基本块 `bb_30f8 -> {bb_3133, bb_3136}`，导致 `hasProvablyNonZeroFirstIntArg` 单块扫描失败、未截断 `error(1, ...)`，保留虚假 fallthrough 边 `bb_3136 -> bb_3140` |
| `gcc13/Os/dd` | 63 | `R8/R10/R11=60 RCX=2 RSP=1` | `R8/R10/R11=60` 归属 `20261209-09`；`RCX=2`（`FUN_57a8`/`FUN_57c9`）同 `version_etc` 变参 `push %rcx` 补位 |
| `gcc13/O2/ls` | 7 | `RDI=4 R14=1 RSP=2` | `RDI=4`（`FUN_8c20`）为 `main` 调用变参 `version_etc`（`FUN_117a0`）前 `push %rdi` 补位；`R14=1` 为非 clobber 的 `entry.gap_read` |
| `gcc13/O3/ls` | 7 | `R9=4 RSP=3` | `R9=4`（`FUN_14990`）为 `main` 调用 `version_etc`（`FUN_153d0`）前 `push %r9` 补位 |
| `gcc13/Os/ls` | 31 | `RCX=8 R11=17 R9=2 RDI=2 RBX=1 RSP=1` | **`RCX=8 + R11=2`（`FUN_fcd3` 调用 `FUN_fa55()`，`intrinsic=8, store=2`）：根因 A**；其余 `R11=13`（`FUN_efb0` 调 `__sprintf_chk` 前 `push %r11`）、`R9=2`（`version_etc` 前 `push %r9`）、`R11=2 + RDI=2`（`FUN_cc08` 调 `FUN_7142` 传 `x86_fp80` 前 `push %r11/%rdi` 补位）均属 `NativeStackPadSlot` 栈补位问题，留给 `20261209-09` / 后续补位专单，本单严格不越界修改 `NativeStackPadSlot.cpp` |

### 3.2 精确根因定位（均属纯 Bug 修复，不涉及 `Arch2.md` 分析阶段增减）

1. **根因 A（模块遍历顺序敏感的 `functionReferencesGlobal` 误报）**：
   - 位置：`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` 中 `InterfaceRewriter::run()`（L921–L940）、`functionReferencesGlobal()`（L2650–L2681）与 `rewriteInternalCall()`（L2993–L3013）。
   - 机制：`rewriteInternalCalls()` 按模块函数顺序改写调用点，并在每个调用点立即调用 `rewriteCallOuts()` 往当前函数体插入调用后寄存器读（`.clobber_read`，即普通 `load @REG` / `notdec.partial_read(@REG, ...)` 指令，需等到 `rewriteBodies()` + `finalize()` 才可能被 DCE）。
   - 在 `Os/ls` 中，`main` 位于 `FUN_fa55` 之前，`FUN_fcd3` 位于 `FUN_fa55` 之后：
     - 改写 `main -> FUN_fa55()` 时，`FUN_fa55` 尚未被 `rewriteInternalCalls()` 插入 `.clobber_read`，`functionReferencesGlobal(FUN_fa55, @RCX/@R11)` 返回 `false`，`main` 侧 `call_in` 被正确擦除；
     - 随后 `rewriteInternalCalls()` 访问 `FUN_fa55` 自身，为其内部嵌套调用插入了临时的调用后 `.clobber_read`（`@RCX`/`@R11`）；
     - 再访问 `FUN_fcd3 -> FUN_fa55()` 时，`functionReferencesGlobal(FUN_fa55, @RCX/@R11)` 实时扫描 `FUN_fa55`，把这些新插入的调用后 `.clobber_read` 误判成 `FUN_fa55` 的入口寄存器读，导致 `FUN_fcd3` 保留 `call_in` 并物化成 `notdec.partial_write(@RCX)` 与 `store @R11`，最终拖出 8 条 `RCX`（`intrinsic=8`）与 2 条 `R11` 残留读（共计 10 条）。
   - 同时，普通非边界的纯写指令（`StoreInst` 仅写 `@REG` 指针、或 `notdec.partial_write` 仅写 `@REG`）本身也不代表读取调用者传入的 `@REG`。

2. **根因 B（`error(const_nonzero, ...)` 条件 noreturn 跨块前驱未穿透 `cmov` 菱形）**：
   - 位置：`lib/passes/register/RegisterEliminationModel.cpp` 中 `hasProvablyNonZeroFirstIntArg()`（L271–L319）。
   - 机制：在 `O3/dd` `main` `bb_30f8`（反汇编 `0x312e..0x313d`）中，源码 `error(1, cond ? EOVERFLOW : 0, ...)` 编译为 `mov $0x1, %edi; cmove %eax, %esi; xor %eax, %eax; call error@plt; nop; test %rdx, %rdx`。提升后 `cmove` 拆成小菱形 `bb_30f8 (store i64 1, ptr @RDI) -> {bb_3133 (partial_write @RSI), bb_3136 (call @error)}`。
   - `hasProvablyNonZeroFirstIntArg` 当前仅在 `call.getParent()`（`bb_3136`）内反向扫描，撞到块首即保守返回 `false`，未能截断 `call @error()`，导致虚假 fallthrough 边 `bb_3136 -> bb_3140` 存活并引入 4 条 `RDX` `.clobber_read`（终结于 `address/control/external/store`），同时破坏了真实 CFG 语义。

## 4. 修复规划与工单规格

### 4.1 允许修改的文件白名单与参考行号段

1. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（参考行号：L920–L945、L2599–L2682、L2989–L3015、成员变量区 L3830–L3895）
   - 在 `createReplacementFunctions()` 之后、`rewriteInternalCalls()` 开始修改任何函数体之前，新增 `collectInternalActiveCalleeGlobalReads()` 预计算所有 `ActiveShapes` 内非声明内部函数的入口全局读集合 `InternalActiveCalleeEntryGlobals`：
     - 扫描函数指令时，对边界节点沿用 `entryBoundaryNeedsRegisterRead(function, global)`（仅 `NativeRegisterBoundaryKind::Entry` 且存在未被 `shape.Params` 覆盖的 `EntryObserved` 位才登记）；
     - 对非边界指令，跳过纯寄存器写（`StoreInst` 写 `@REG` 且值操作数不引用 `@REG`、`notdec.partial_write` 写 `@REG` 且值操作数不引用 `@REG`），仅当其它操作数引用已登记的寄存器全局 `Units` 时才记入集合。
   - `rewriteInternalCall()` 的 `internalActiveShape` 分支改查预计算的 `internalActiveCalleeReadsGlobalAtEntry(*callee, info->Global)`，保证结果与模块函数排列顺序完全无关；移除不再使用的 `functionReferencesGlobal()`。
2. `lib/passes/register/RegisterEliminationModel.cpp`（参考行号：L262–L321，及文件顶部 includes）
   - 将 `hasProvablyNonZeroFirstIntArg` 中的单块扫描抽为三态辅助函数 `scanBlockForNonZeroFirstIntArg(block, startInst)`（`ProvenNonZero` / `NotProven` / `Transparent`）；
   - 若 `call.getParent()` 扫描至块首仍为 `Transparent`，沿前驱 CFG 做有界全路径反向检查（`MaxVisitedBlocks = 32`、`visitedFullBlocks` 不提前放入 `callBlock` 以防自环绕过、`sawProven` 防空转不可达环）：仅当每条前驱路径都在撞到函数入口、`isAnalyzableCall`、非常量/零值/重叠窄写或块预算上限之前到达 `ProvenNonZero` 且至少观察到一次 `ProvenNonZero` 时才返回 `true`。
3. `tests/native_register_interface_test.cpp`（文件末尾）：
   - 正例：`testVoidInternalCalleeBeforeCallerDropsClobberCallIn`——将 `void ()` 内部 callee 排在 caller 之前且 callee 内含嵌套调用产生调用后 `@RCX` `call_out -> exit`（无入口观察位），验证 caller 的 `call_in(@RCX)` 被擦除且不留下 `partial_write`/`clobber_read`；
   - 负例：`testVoidInternalCalleeWithRawRegisterLoadKeepsCallIn`——`void ()` 内部 callee 含非边界原始 `load @RCX`（且排在 caller 之前），验证 caller 的 `call_in(@RCX)` 仍被保留物化。
4. `tests/native_register_localssa_test.cpp`（文件末尾）：
   - 正例：`testConditionalNoReturnErrorAcrossCmovDiamondTruncates`——复现 `entry (store @RDI 1) -> {cmov_true (partial_write @RSI), call_bb (call @error)}` 菱形，验证 `@error` 后被截断为 `unreachable` 且后继块消除；
   - 负例 1：`testConditionalNoReturnErrorMixedPredecessorStatusKeepsCode`——一条前驱写 `RDI=1`、另一条前驱写 `RDI=0`，验证不截断；
   - 负例 2：`testConditionalNoReturnErrorHelperCallOnOneBranchKeepsCode`——一条前驱在 `store @RDI 1` 后经由含普通调用的分支到达 `@error`，验证不截断。

### 4.2 Soundness 护栏与验收计划

- **护栏 1（入口读保真）**：`collectInternalActiveCalleeGlobalReads` 完整保留非边界真实读（`load`/`partial_read`/不透明地址引用）以及 `entryBoundaryNeedsRegisterRead` 为真的 `notdec.reg.entry` 缺口通道，绝不丢失真实入口参数通道。
- **护栏 2（条件 noreturn 全路径证明）**：`hasProvablyNonZeroFirstIntArg` 仅在所有前驱路径严格证明 `RDI[0:32)` 非零且无普通调用 clobber、不碰函数入口、不超过 32 块预算、且存在至少一次非零写见证时才截断；`callBlock` 本身不入 `visitedFullBlocks`，自环经 `call` 时自动判定 `NotProven`。
- **工单拆分**：两处改动各自独立、体量小且同属轻量单测链路（`native_register_interface_test` + `native_register_localssa_test`），合并为单个聚焦 `dsh` 工单 T1 在独占 worktree `NotDec-bin2llvm1` 中实施；审后由 Reviewer 独立复跑小单测、增量重跑 7 个 Bench case（含 `Os/cat`、`Os/expr`、`O3/dd`、`Os/dd`、`O2/ls`、`O3/ls`、`Os/ls`）并执行 LLVM 22 `llvm-as`/`opt -passes=verify` 与真实 IR 语义抽检。


## 5. 实施摘要与验收记录

### 5.1 改动摘要（由 `dsh` 在 `NotDec-bin2llvm1` 实施，Reviewer 全量审计 `git diff` 通过）

1. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
   - 新增 `InternalActiveCalleeEntryGlobals` 并在 `createReplacementFunctions()` 后、`rewriteInternalCalls()` 前运行 `collectInternalActiveCalleeGlobalReads()`，一次性预计算各非声明 `ActiveShapes` 内部函数真正会以入口寄存器读消费的全局集合（忽略 `call_in/call_out/exit` 边界节点与无未覆盖 `EntryObserved` 位的 `entry` 节点，同时忽略纯写入目标 `StoreInst` / `notdec.partial_write`）。
   - `rewriteInternalCall()` 的 `internalActiveShape` 分支改查 `internalActiveCalleeReadsGlobalAtEntry()`，移除顺序敏感的 `functionReferencesGlobal()`。
2. `lib/passes/register/RegisterEliminationModel.cpp`
   - 将 `hasProvablyNonZeroFirstIntArg()` 的块内反向扫描抽为三态 `scanBlockForNonZeroFirstIntArg()`（`ProvenNonZero` / `NotProven` / `Transparent`），并在单块为 `Transparent` 时做有界（`MaxVisitedBlocks = 32`）全路径前驱 CFG 检查；`callBlock` 不预先入 `visitedFullBlocks` 且要求 `sawProven == true`，保证回边与空转不可达环均保持 sound。
3. `tests/native_register_interface_test.cpp`
   - 新增正例 `testVoidInternalCalleeBeforeCallerDropsClobberCallIn` 与负例 `testVoidInternalCalleeWithRawRegisterLoadKeepsCallIn`。
4. `tests/native_register_localssa_test.cpp`
   - 新增正例 `testConditionalNoReturnErrorAcrossCmovDiamondTruncates` 与两条负例 `testConditionalNoReturnErrorMixedPredecessorStatusKeepsCode`、`testConditionalNoReturnErrorHelperCallOnOneBranchKeepsCode`。

### 5.2 单元测试与回归校验

- `native_register_interface_test`：PASS（exit 0）
- `native_register_localssa_test`：PASS（exit 0）
- `native_register_demand_test`：PASS（exit 0）
- `native_register_summary_test`：PASS（exit 0）
- `fortune` x86_64：`reads=0 (0/0/0/0)`，LLVM 22 `llvm-as` + `opt -passes=verify` PASS
- `fortune` i386：`reads=11 (11/0/0/0)`，LLVM 22 `llvm-as` + `opt -passes=verify` PASS

### 5.3 Coreutils 7 个代表性 Case 指标对比（`--start-stage stack-frame-rewrite --config default-pipeline.json`）

全部 7 个产物均经 LLVM 22 `llvm-as` + `opt -passes=verify` 校验通过（退出码 0）：

| Case | `b1dc360`（建档） | `a33edc0`（基线） | 修复后 | 关键变化 |
|---|---:|---:|---:|---|
| `gcc13/Os/cat` | 6 (`RCX=5, RSP=1`, `intrinsic=3`) | 3 (`RCX=2, RSP=1`, `intrinsic=0`) | 3 (`RCX=2, RSP=1`, `intrinsic=0`) | 保持（剩余 `RCX=2` 为 `version_etc` 变参 `push %rcx` 补位） |
| `gcc13/Os/expr` | 5 (`RDX=4, RSP=1`, `intrinsic=4`) | 1 (`RSP=1`, `intrinsic=0`) | 1 (`RSP=1`, `intrinsic=0`) | 保持（`RDX` 已清零） |
| `gcc13/O3/dd` | 5 (`RDX=4, RSP=1`) | 5 (`RDX=4, RSP=1`) | **1 (`RSP=1`)** | **`RDX: 4 -> 0`**（`address/control/external/store` 4 读全部清零） |
| `gcc13/Os/dd` | 71 (`R8/10/11=60, RCX=10, RSP=1`, `intrinsic=8`) | 63 (`R8/10/11=60, RCX=2, RSP=1`, `intrinsic=0`) | 63 (`R8/10/11=60, RCX=2, RSP=1`, `intrinsic=0`) | 保持（`R8/10/11=60` 归属 `20261209-09`） |
| `gcc13/O2/ls` | 16 (`RCX=7, RDI=4, ZMM0=2, RSP=2, R14=1`, `intrinsic=7`) | 7 (`RDI=4, R14=1, RSP=2`, `intrinsic=0`) | 7 (`RDI=4, R14=1, RSP=2`, `intrinsic=0`) | 保持（`RDI=4` 为 `version_etc` 变参 `push %rdi` 补位） |
| `gcc13/O3/ls` | 13 (`RCX=6, R9=4, RSP=3`, `intrinsic=6`) | 7 (`R9=4, RSP=3`, `intrinsic=0`) | 7 (`R9=4, RSP=3`, `intrinsic=0`) | 保持（`R9=4` 为 `version_etc` 变参 `push %r9` 补位） |
| `gcc13/Os/ls` | 40 (`RCX=14, R11=17, R9=2, RDI=2, ZMM0=2, RSP=2, RBX=1`, `intrinsic=18`) | 31 (`RCX=8, R11=17, R9=2, RDI=2, RBX=1, RSP=1`, `intrinsic=8`) | **21 (`R11=15, R9=2, RDI=2, RBX=1, RSP=1`, `intrinsic=0`)** | **`RCX: 8 -> 0`、`R11: 17 -> 15`、`intrinsic: 8 -> 0`**（净减 10 条读） |

相对 `a33edc0` 基线净消除 **14 条** 残留读（`O3/dd` -4、`Os/ls` -10），7 个 case 的 `intrinsic` 终结残留读全部降至 **0**。

### 5.4 真实 IR 语义抽检

- **`O3/dd` `main` `bb_30f8`..`bb_3140`**：对照反汇编 `0x312e..0x3140`（`mov $1, %edi; cmove %eax, %esi; xor %eax, %eax; call error@plt; nop; test %rdx, %rdx`），修复后 IR 精确还原为 `%RSI.arg.wide670 = select i1 %110, i64 75, i64 0` + `call void (i64, i64, i64, ...) @error(i64 1, i64 %RSI.arg.wide670, i64 62152, ...)` + `unreachable`；虚假 fallthrough 边 `bb_3136 -> bb_3140` 已彻底移除，`bb_3140` 仅剩唯一真实前驱 `%bb_3199` 且 4 条虚假 `RDX` PHI/重组指令全部消失。
- **`Os/ls` `FUN_fcd3` `bb_101da` 与 `bb_1024b`**：对照 `FUN_fa55()` 签名（无参 void 且函数体不读取 `@RCX`/`@R11`），修复后 `bb_101da` 化简为干净的 `tail call void @FUN_fa55(); br label %common.ret`，`bb_1024b` 化简为 `call void @FUN_c73f(); call void @FUN_fa55(); call void @FUN_9491()`，全模块 `notdec.partial_write` 清零。
