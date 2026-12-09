# 20261209-02 NativeStackPadSlot 序言补位 Helper 穿透与尾声回收修复计划

## 0. 用户原始 Prompt

> 对，容易修复的启动修复一下吧，如果是语义难以静态分析推理出来的还是先放一放。修复bug的可以直接合并，但是如果是涉及Arch2.md里面那种分析架构和步骤的增减的必须要先讨论。
>
> 只需要分析问题并规划，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。开始每次修复都创建新的单独的log文件。每个任务都最好创建独立的session而不能始终共享session。另外，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。

---

## 1. 现状与根因定位（纯 Bug 修复，不改 Arch2 架构与阶段）

基于 GCC 13 coreutils `smoke-14` 基线（`20261209-baseline-gcc13-smoke14-a80f8ee`）对 `Os/dd`、`Os/ls` 的实测反汇编与 `NOTDEC_TRACE_PAD` 追踪，发现 `lib/passes/stack/NativeStackPadSlot.cpp` 中序言对齐补位（GCC `-Os` 用 `push <scratch>` 替代 `sub $8,%rsp`，尾声用 `pop <scratch>` 替代 `add $8,%rsp`）存在两处直接 bug：

1. **Bug A — `identifyProloguePad()`（`NativeStackPadSlot.cpp:928-931`）未跳过 lifter helper 调用**：
   - 现有代码在入口块扫描中写死 `if (llvm::isa<llvm::CallBase>(inst)) return;`。
   - 在 `Os/dd` `FUN_57c9`（`proper_name_lite`）中，GCC `-Os` 在 callee-saved 保存后、序言补位 `push %rcx` 之前调度了 `xor %edi, %edi`（提升为 `call void @notdec.partial_write.i64.i32(ptr @RDI, i32 0, i64 0)`），直接触发 `isa<CallBase>` 提前退出，导致 `push %rcx` 完全未被识别。
   - **修复**：改为仅在 `!isLifterHelper(*call)`（真实函数调用）时提前返回，遇到 `notdec.*`/`llvm.*` helper 时 `continue`。

2. **Bug B — `decideReclaims()`（`NativeStackPadSlot.cpp:1489-1511`）未放行序言补位槽的尾声 `pop` 回收**：
   - `NOTDEC_TRACE_PAD=FUN_a029` 在 `Os/dd` `write_output` 上实测输出：
     ```text
     PROLOGUE_PAD fn=FUN_a029 off=-40 reg=RCX
     PADPOP FUN_a029 off=-40 reg=RDX calls=1 defs=1 keep=non-outgoing
     ```
   - `identifyProloguePad()` 已正确识别序言补位 `push %rcx`（`off=-40`），但尾声的 `pop %rdx; pop %rbx; pop %r12; pop %r13; pop %rbp; ret` 所读的 `off=-40` 属于**函数自身的序言补位槽**，并不落在任何被调函数的 `OutgoingRegionKeys` 中。
   - 因此 `decideReclaims()` 以 `keep=non-outgoing` 拒改该 `pop`，随后 `applyPairFixpoint()` 因发现该槽存在未改写的 `load` 而把序言 `push %rcx` 撤销（`Os/dd` 统计 `prologue_pads=6 prologue_rewritten=2 pair_unmarked_pushes=4`），导致 `FUN_a029`、`FUN_a0bb`、`FUN_95ec`、`FUN_427e` 等函数的 `push %rcx`/`push %rdx` 残留并向上游调用者透传虚假参数/返回槽与 `RCX.clobber_read`。

**保守暂缓范围（本计划不做）**：
- 变参调用前的 `-Os` 对齐 `push`（如 `vasnprintf` 在 `__snprintf_chk` 前的 `push %r11/%r10`，`skipped_variadic`）：因变参调用点无法从 callee 固定签名确定栈参数边界 `D`，贸然改写可能误伤真实传出变参槽，按用户原则与 `MatchingCompiler.md` 原则暂缓，不在本 bug 修复工单中处理。

---

## 2. 精确修改规格与 Soundness 护栏

- **Worktree / 分支**：主 worktree `/sn640/NotDec/external/NotDec-bin2llvm`（`main`）
- **允许修改文件（严格边界）**：
  - `lib/passes/stack/NativeStackPadSlot.cpp`
  - `tests/native_stack_pad_slot_test.cpp`
- **参考行号**：
  - `lib/passes/stack/NativeStackPadSlot.cpp:920-968`（`identifyProloguePad`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1340-1514`（`collectReclaimCandidates`、`decideReclaims`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1515-1620`（`applyPairFixpoint`）
  - `tests/native_stack_pad_slot_test.cpp:274-445`（`testProloguePad`、`testSameRegisterSpillKept`、`testStackTopLocalReloadKept`）

### 2.1 `identifyProloguePad()` 修复
在 `NativeStackPadSlot.cpp:928-931`：
```cpp
if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
  if (!isLifterHelper(*call)) {
    return;
  }
  continue;
}
```

### 2.2 `decideReclaims()` 序言补位尾声 `pop` 安全放行
新增辅助判据 `isProloguePadEpilogueReclaim(const PopRecord &record, const llvm::SmallPtrSetImpl<llvm::StoreInst *> &defs)`，仅当以下条件**全部同时满足**时返回 `true`（否则保持 `keep=non-outgoing`）：

1. **序言补位存在且仍激活**：`ProloguePadPush != nullptr && PadPushSet.count(ProloguePadPush) != 0`；
2. **精确同槽且唯一到达定义**：`ProloguePadPush` 的 `PushRecord` 存在，且 `record.Key == prologuePush.Key`、`!record.Blocked && defs.size() == 1 && defs.count(ProloguePadPush) == 1`；
3. **非 callee-saved 寄存器**：`CalleeSaved.count(record.Register) == 0`；
4. **真正的 `pop`（有 `+8` 栈指针回收，区分 `mov (%rsp), %reg` 本地重载）**：在 `record.Load->getParent()` 中，从 `record.Load` 到 `record.RegisterStore` 之间（或紧随 `record.RegisterStore` 之前/之后且在下一条非 helper 指令前）存在对 `@RSP`（`SPName`）写入且 `spDeltaOfStore` 为 `+8` 的 `StoreInst`（注意：在 `testStackTopLocalReloadKept` 中 `mov (%rsp), %r11` 无 `@RSP` `+8` 写，必然被拒绝）；
5. **尾声死寄存器护栏**：
   - `record.Load->getParent()` 的终结指令为 `llvm::ReturnInst`；
   - 从 `record.RegisterStore->getNextNode()` 走到块尾 `ReturnInst` 期间：
     - 不存在非 lifter-helper 的 `CallBase`（即后续不再有函数调用）；
     - 不存在对 `record.Register` 的任何读（既无读 `@REG` 的 `LoadInst`，也无读 `@REG` 的 `notdec.partial_read.*` 调用；若中途出现对 `record.Register` 的全宽覆写 `StoreInst` 则可提前判定死值通过）；
   - 特别保护 ABI 返回寄存器（`RAX` / `RDX`）：若 `record.Register` 未在 `record.RegisterStore` 之后到 `ReturnInst` 之间被覆写，且 `record.Register == prologuePush.Register`（例如 `push %rax; ...; pop %rax; ret` 或 `push %rdx; ...; pop %rdx; ret`），保守拒绝改写（避免误删真实保存返回值再弹回返回的极少数序列；而 GCC `-Os` 生成的 `push %rcx ... pop %rdx; ret` 或 `push %rdx ... pop %rax; ret` 在 `record.Register != prologuePush.Register` 时仍可放行——更严格地，当 `record.Register == "RAX"` 且未在尾声被覆写时，还要求 `prologuePush.Register` 在入口块 `ProloguePadPush` 之前无任何局部写入，避免把 `mov %rbx, %rcx; push %rcx; ...; pop %rax; ret` 误删）。

在 `decideReclaims()` 中，当 `!inOutgoingRegion` 时：
- 若 `isProloguePadEpilogueReclaim(record, defs)` 为 `true`，则允许 `record.Rewrite = true`（trace 打 `rewrite=prologue-reclaim`）；
- 否则保持 `++Summary.ReclaimNonOutgoingKept; continue;`。

### 2.3 新增单元测试（`tests/native_stack_pad_slot_test.cpp`）
1. **正例 1**：序言 callee-saved `push %rbx` 之后存在 `notdec.partial_write.i64.i32(@RDI, 0, 0)`，再接 `push %rcx`，函数体含一次 `call`，尾声为 `pop %rdx`（带 `RSP += 8`）+ `pop %rbx` + `ret`（还原 `proper_name_lite` / `write_output` 形态）→ `ProloguePadsFound == 1`、`ProloguePadsRewritten == 1`、`ReclaimLoadsRewritten == 1`、`PairUnmarkedPushes == 0`，且 `@RCX` 读与 `@RDX` 写均消除。
2. **正例 2**：序言 `push %rdx` 经 `call` 后尾声 `pop %rax; pop %rbx; ret`（还原 `copy_with_block` 形态，`%rdx` 入口未写且 `pop %rax` 异寄存器）→ 序言 `push` 与尾声 `pop` 成对消除。
3. **负例 1**：`push %rcx` 后尾声 `pop %rdx`，但 `ret` 前读取了 `@RDX`（非死寄存器）→ 拒绝改写 `pop`，`applyPairFixpoint` 撤销 `push`，`ReclaimLoadsRewritten == 0`、`ProloguePadsRewritten == 0`。
4. **负例 2**：`push %rax` 后尾声 `pop %rax; ret`（同寄存器且为 ABI 返回寄存器、尾声未覆写）→ 保守拒绝改写，两者保留。
5. **负例 3**：`push %rcx` 后尾声用 `mov (%rsp), %rdx`（无 `RSP += 8` 调整）加载该槽 → 拒绝改写，两者保留。

---

## 3. 分级验收标准

1. **工单轻量验收（dsh 内）**：
   - `ninja -C build native_stack_pad_slot_test` 退出 0；
   - `./build/bin/native_stack_pad_slot_test` 退出 0（所有新老单测全绿）；
   - 严禁在工单内重链 `notdec-native-llvm` 或跑全量 `ctest`。
2. **编排者合流后里程碑验收**：
   - 重建 `notdec-native-llvm`，对 `Os/dd`、`Os/ls`、`Os/cat`、`Os/tail` 用缓存的 `001-stack-frame-rewrite-before.bc` + `--start-stage stack-frame-rewrite` 验证：
     - `Os/dd` `FUN_57c9`（`proper_name_lite`）、`FUN_a029`（`write_output`）、`FUN_a0bb`（`copy_with_block`）不再产生虚假 `RCX`/`RDX` 参数/返回槽及 `RCX.clobber_read`；
   - 全量 `smoke-14`（56 例）及 `fortune` x86_64/i386 回归 `verify` 全通过、reads 净降且抽查 IR 语义与汇编一致。

---

## 4. 执行与实测记录

### 4.1 提交记录
- **`1a41210`**（主 worktree，独立 `dsh` 会话 `/tmp/dsh-20261209-02.jsonl`，`exit=0`，`completed`）：
  - 修改 `lib/passes/stack/NativeStackPadSlot.cpp` 与 `tests/native_stack_pad_slot_test.cpp`（新增 5 组正负例单测）；
  - 实施了 `identifyProloguePad()` 跳过 `isLifterHelper` 与 `decideReclaims()` 的 5 条尾声序言补位回收护栏（并保守适配 lifter 常见的仅含 `phi`+`ret` 的 `common.ret` 块形态）。

### 4.2 联合回归与里程碑验收（`b1dc360`，与 `20261209-03` 合流后实测）
- **单元测试**：`native_stack_pad_slot_test`、`native_register_interface_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_summary_test` 全绿通过。
- **`fortune` 双架构回归**：
  - `x86_64`：LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=0`；
  - `i386`：LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=11`（无回退）。
- **Coreutils `smoke-14`（56 例，`--start-stage stack-frame-rewrite`，总耗时 7.41 s）**：
  - 运行产物：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/`
  - 56/56 `ok`、56/56 `verify` 通过、`unknown=0`、`abi_undefined=0`、`poison=0`；
  - 总残留读 `528 → 434`（**-94 / -17.8%**），其中边界读 `100 → 26`（**-74%**），`abi_return` sink `4 → 0`；
  - 21 个 case 改善、**0 个 case 残留读上升**（最大改善：`Os/ls` `63→43 (-20)`、`Os/dd` `82→71 (-11)`、`O3/ls` `23→13 (-10)`、`O2/md5sum` `10→1 (-9)`）；
  - 实测 IR 核对：`Os/dd` `FUN_a029`（`write_output`）恢复为干净的 `define internal void @FUN_a029()`，不再向调用者透传虚假 `RCX` 参数/返回槽。
- **保守留白**：`Os/dd` 的 `FUN_57c9`（`proper_name_lite`）与 `FUN_a0bb`（`copy_with_block`）虽已命中 `PROLOGUE_PAD`，但在 `collectDefs` 中因存在多次内部调用导致 `record.Blocked=true`，按保守护栏未强改，留作后续专项分析。

