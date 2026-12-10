# 20261210-05 Coreutils test/[/stat/date 单函数对称 clobber store 簇（O2/O3）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：单个函数内成簇的 `.clobber_read` 残留读，终结 sink 全部为 `store`，kind 多为 `range_entry`，unit 为对称的 caller-saved 寄存器组（`R8/R9/R10/R11/RCX`，O3/test 另含 `RSI`），读数呈 10/15/20/30 等规则倍数
- **受影响范围**：7 个 case 共 731 条读（占全 run 1336 条的 55%）：`O2/[(104)`、`O3/[(126)`、`O2/test`(104)、`O3/test`(126)、`O2/stat`(103)、`O3/stat`(115)、`O2/date`(54，仅 `R10`)。`[` 与 `test` 同源（test.c），四者数值两两相等；同一批 binary 的 O0/Os 均为 0 读。每 case 高度集中于单个函数：`O3/test FUN_4dd0`(115/126)、`O3/stat FUN_9450`(115/115)、`O2/date FUN_66f0`(50/54)。
- **建议分支名**：`fix/test-stat-date-clobber-cluster`

## 1. 问题现象与关键指标

`gcc13/O3/stat` 的 `audit.txt`（全部 115 条读在一个函数、一个 sink）：

```text
Native register read audit: reads=115 entry=0 range_entry=115 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: store=115
  units: R10=20 R11=20 R8=30 R9=30 RCX=15
```

`gcc13/O2/date`：`reads=54 sink store=54, units: R10=54`（单 unit 簇，`FUN_66f0` 占 50）。
`gcc13/O3/test`：`reads=126 entry=9 range_entry=117, sinks: store=126, units: R10=30 R11=20 R8=20 R9=30 RCX=15 RSI=11`。

代表性残留读数值名呈等差序号，如 `FUN_9450:%RCX.clobber_read`、`%RCX.clobber_read216/219`、`%R9.clobber_read222/225`（stat）；`date` 为 `%R10.clobber_read86/355/358/...`。

Dispatcher 代表 trace（只读，未做根因分析）：

```text
$ TOOL O3/stat/out.ll --register-read-audit --register-read-trace 'FUN_9450:%RCX.clobber_read'
FUN_9450:RCX.clobber_read RCX[32:32] kind=range_entry unobserved=false survival=
  [store]
    FUN_9450:<badref>
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O3/stat/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_9450:%RCX.clobber_read'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases stat \
  --run-id repro-clobber-cluster-wave3 --jobs 1 --start-stage stack-frame-rewrite
```


---

## 3. 根因分析（Reviewer 调研结论）

### 3.1 真实机器码语义与残留读根源

对照 `O3/stat`（`FUN_9450`，gnulib `vasnprintf`）、`O2/stat`（`FUN_8070`，同源 `vasnprintf`）、`O3/test` & `O3/[`（`FUN_4dd0`，同源 `vasnprintf`）、`O2/test` & `O2/[`（`FUN_4b80`，同源 `vasnprintf`）以及 `O2/date`（`FUN_d7f0 -> FUN_9380 -> FUN_92a0 -> FUN_66f0`）的反汇编、`000-instcombine-after.bc` 快照与终态 `out.ll`，本批 7 个 case 共 731 条读中，单函数对称 `.clobber_read` store 簇（705 条；其余 26 条为 `O3/test`/`[` 的 `RSI=11×2` 与 `O2/test`/`[` 的 `R14=2×2` 无关读）全部源自 **GCC -O2/-O3 对 x86-64 SysV `call @__snprintf_chk` 栈槽分配/回收的 `push`/`pop` 替代指令**，落入 `lib/passes/stack/NativeStackPadSlot.cpp`（`e2a6dfd` 引入的 `identifyClobberedCallsitePads()`）尚未覆盖的 3 类正交场景（以及 1 类需保守保留的边界）：

1. **场景 A — 16 字节 `long double`（`x86_fp80`）栈实参槽双 `push` 分配 + `fstpt (%rsp)` 覆写**：
   - `O3/stat FUN_9450` `bb_b248`（`R10=20`）与 `O3/test`/`[` `FUN_4dd0` `bb_6c5a`（`R10=30`）：
     `push %r10; lea -0x3fc(%rbp),%r9; push %r10; fstpt (%rsp); jmp bb_ab44 -> call __snprintf_chk; pop %rcx; mov ...,%rdi; pop %rsi; mov ...,%rsi`。
   - `O2/stat FUN_8070` `bb_9337`（`R11=33`）与 `O2/test`/`[` `FUN_4b80` `bb_5e87`（`R11=22`）：
     `push %r11; lea -0x3fc(%rbp),%r9; push %r11; fstpt (%rsp); call __snprintf_chk; pop %rsi; ...; mov ...,%rsi; pop %rdi`。
   - 根因：GCC 用两条 8 字节 `push %reg` 替代 `sub $16, %rsp` 分配 16 字节 `long double` 栈槽，再用 `fstpt (%rsp)`（`store i80`）写入低 10 字节 `[-16, -6)`，高 6 字节 `[-6, 0)` 为 x86-64 SysV `long double` ABI 未初始化填充。现有 `maybeIdentifyClobberedPush()`（`NativeStackPadSlot.cpp:2028-2102`）因三个原因漏判：(i) `InstCombine` 将两条 `load @REG` CSE 为单条双用 `load`，被 `!value->hasOneUse()` 拒绝；(ii) `store i80` 重叠 `[-8, 0)`，被 `validateForwardLayout` 拒绝；(iii) `O2/stat bb_9348` 中 `pop %rdi` 的死值检查命中 `MaxDeadBlocks=64`（实际需扫 101 块）及 `native_indirect_default_8763` 的 `unreachable` 返回 `false`。

2. **场景 B — 外部调用后 outgoing 回收 `pop %reg` 与调用点补位 `push %reg` 形成跨循环死锁（+ `isRegisterDeadAfter` 三处缺陷）**：
   - `O3/stat FUN_9450`（`O3/test`/`[` `FUN_4dd0` 同构）：
     - `bb_a6e4`（`R8=30`）：`push %r8; ...; push %rax; call __snprintf_chk; pop %r9; pop %r10`；
     - `bb_b2b1 -> bb_a769`（`R9=30`）：`push %r9; push %rax; jmp bb_a769 -> call __snprintf_chk; pop %rdi; ...; pop %r8`；
     - `bb_b25b -> bb_a41c`（`R11=20`）：`push %r11; push %rax; push %rax; push %rax; fstpt; jmp bb_a41c -> call __snprintf_chk; add $32,%rsp`，被 `bb_a55b`（`call __snprintf_chk; pop %r11; pop %rdx`）阻断。
   - `O2/stat FUN_8070`（`O2/test`/`[` `FUN_4b80` 同构）：
     - `bb_9ebe`（`R8=20`）：`push %r8; ...; call __snprintf_chk; add $48,%rsp`，被 `bb_9213`（`call __snprintf_chk; ...; pop %r8; ...; pop %r9`）阻断；
     - `bb_9f1a -> bb_9052`（`R9=20`）：`push %r9; ...; call __snprintf_chk; add $32,%rsp`，被 `bb_9213`（`pop %r9` 读取 `bb_91ed` 的 `sub $8,%rsp` 未初始化槽！）阻断。
   - 根因：GCC 用 `pop %rA; pop %rB` 替代 `add $16, %rsp` 回收 `@__snprintf_chk` 的 16 字节 outgoing 实参区（按 x86-64 SysV ABI §3.2.2，调用后 outgoing 槽由 callee 拥有并可改写，不承载跨调用保存值；且前驱槽写入的是不同寄存器或未初始化 `sub $8,%rsp`）。由于 `decideReclaims()` 未对动态 `alloca` 后的外部变参调用消除这些 `pop %reg`，它们在 `hasPureExternalClobber()` 中伪装成“局部写入 `@R8/@R9/@R10/@R11`”，同时它们的唯一前向读者又恰恰是同函数的补位 `push %reg`，形成互锁。
   - 此外，`isRegisterDeadAfter()`（`NativeStackPadSlot.cpp:1808-1921`）存在三处独立缺陷导致死值判定漏判：
     1. `registerFullyOverwritten()` 仅识别 `StoreInst`，未识别 x86-64 32 位零扩展写生成的成对 `notdec.partial_write.i64.i32(..., 0)` + `notdec.partial_write.i64.i32(..., 32)`（如 `bb_a6b4` 等对 `@R9` 的全宽覆写）；
     2. `UnreachableInst`（如 jump table 的 `native_indirect_default_*` 块 `call @llvm.trap(); unreachable`）因 `getNumSuccessors() == 0` 被误判为 `false`；
     3. 前向死值检查是“不可达任何读”的安全性质，却用 DFS `active.count(block)` 拒绝所有无读循环，且 `MaxDeadBlocks=64` 不足（`vasnprintf` 的 `R10`/`R11` 需扫 ~291 块），遇到无读纯叶内部函数（如 `FUN_7490`/`FUN_6860` 即 `mbszero`: `movq $0,(%rdi); ret`）时也未穿透。

3. **场景 C — 内部 callee 在全部返回路径上必然执行标准外部调用的 clobber 传递（`O2/date` `R10=54`）**：
   - `O2/date` `FUN_d7f0` `bb_e6a4`：`push %r10`（48 字节 outgoing 区的最外层 `[-8, 0)`，`__snprintf_chk` 格式串 `0x16248` 实测仅 6 个 `%s`，即 `R9` + 5 个栈槽 `D=40`，`[RSP+40]` 确为补位槽）→ 经 `bb_e6bb`/`bb_e6bf` 菱形 `cmove` → `call @__snprintf_chk` → `add $0x30, %rsp`。
   - 根因：到达 `bb_e6a4` 的两条前驱均刚调用内部函数 `@FUN_9380`。`@FUN_9380` 在**全部返回路径**上无条件执行标准外部调用 `call @fwrite`（支配所有 `ret`），因此在 x86-64 SysV ABI 下：GCC `-fipa-ra` 不可能跨 `@FUN_9380` 保留调用者的 `@R10`，且 `@R10` 不属于 `Abi.Outputs` 也不可能作为返回值。现有 `hasPureExternalClobber()`（`NativeStackPadSlot.cpp:1497`）一刀切拒绝所有内部调用，未将“全返回路径必调标准外部函数”的内部 callee 视为非返回 caller-saved 寄存器的 clobber 屏障，导致 `@R10` 活跃性逆传至 `FUN_9380 -> FUN_92a0 -> FUN_66f0` 产生全部 54 条 `clobber_read`。

4. **保守保留边界 — `O3/stat`/`test`/`[` `bb_bdc0`（`RCX=15`）与 `O2/stat`/`test`/`[` `bb_9434`（`RCX=30`）**：
   - 在 `bb_bdc0` / `bb_9434` 处，`RCX` 在循环入口与多数回边上确为外部调用 clobber，但在可达循环回边 `bb_be35 -> bb_be91/bb_bef9 -> bb_bd9d`（`O2/stat`: `bb_90a1 -> bb_9700 -> bb_872b`）上存在一条真实非 `pop` 写 `movslq %eax/%edx, %rcx`，且 `@__snprintf_chk` 格式串为运行时动态构造。在没有动态格式串参数个数证明的前提下，放行“非 `pop` 局部写循环回边”会误伤合法 C 循环（首轮忽略未初始化实参、次轮读取循环体写入的实参），因此严格遵循 soundness 原则予以**保守保留**（不打启发式特判）。

### 3.2 架构评估

- **不涉及 `Arch2.md` 分析阶段的增减**：所有改动均局限于现有 `stack-frame-rewrite` 阶段内的 `NativeStackPadSlot`（`lib/passes/stack/NativeStackPadSlot.cpp`）及配套统计/单测，不新增/删减 `Arch2.md` 分析阶段。
- 按 `workflow/Reviewer.md` 阶段 D 情况 1（纯 Bug 修复）推进。

---

## 4. 精确修改规格与 Soundness 护栏

- **Worktree / 分支**：`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm1`（分支 `fix/test-stat-date-clobber-cluster`，基于 `main` `2f32094`）
- **允许修改文件白名单（严格限定）**：
  - `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`（仅在需要新增统计字段时修改；若复用现有 `ClobberedPadPushesFound/Rewritten` 与 `ReclaimLoadsFound/Rewritten`，可不改头文件）
  - `lib/passes/stack/NativeStackPadSlot.cpp`
  - `tests/native_stack_pad_slot_test.cpp`
- **参考行号段**：
  - `lib/passes/stack/NativeStackPadSlot.cpp:737-768`（`FunctionProcessor` 构造与 `run()`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1378-1750`（`overlapsPadSlot`、`hasPureExternalClobber`、`validateForwardLayout`、`verifyReclaim`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1751-2175`（`isDeadPadReclaim`、`registerFullyOverwritten`、`isRegisterDeadAfter`、`maybeIdentifyClobberedPush`、`identifyClobberedCallsitePads`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:2765-2851`（`applyRewrites()` 与成员变量）
  - `lib/passes/stack/NativeStackPadSlot.cpp:2885-2974`（`runNativeStackPadSlotPhase()` 模块级预计算与逐函数执行）
  - `tests/native_stack_pad_slot_test.cpp:1765-1818`（单测入口与 `main()`）

### 4.1 改进 1：修复 `isRegisterDeadAfter()` 的 4 处精确性缺陷

在 `lib/passes/stack/NativeStackPadSlot.cpp:1789-1921`：
1. **按位掩码跟踪全宽覆写**：在每个块的前向扫描中维护 `uint64_t overwrittenMask = 0`（对 8 字节全宽 `fullMask = ~uint64_t{0}`）：
   - 全宽 `StoreInst`（`storeSize >= fullWidth`）直接置 `overwrittenMask = fullMask` 并终止本路径；
   - `notdec.partial_write.*`（用 `parseNativeRegisterPartialWrite(*call)` 解析 `BitOffset` 与 `WriteWidth`）：若目标为 `registerName` 且 `BitOffset < 64`，把 `[BitOffset, min(64, BitOffset + WriteWidth))` 置入 `overwrittenMask`；一旦 `overwrittenMask == fullMask` 即终止本路径；
   - `LoadInst` 读 `registerName`：若不在可选的 `ignoredReads` 集合中且 `overwrittenMask != fullMask`，立即返回 `false`；
   - `notdec.partial_read.*` 读 `registerName`（用 `parseNativeRegisterPartialRead(*call)` 解析 `BitOffset` 与 `ReadWidth`）：若对应读位掩码 `(readMask & ~overwrittenMask) != 0`（或无法解析），立即返回 `false`。
2. **`UnreachableInst` 视为安全终结**：不可达/trap 路径（如 `call @llvm.trap(); unreachable`）不可能再读寄存器，终止本路径（不返回 `false`）。
3. **有界 full-block `visited` 迭代 worklist（正确处理无读循环）**：
   - 将递归 DFS 改为显式 worklist `(BasicBlock *Block, Instruction *Start, bool FullBlock)`，仅当 `FullBlock == true`（从块首扫描）时登记 `visited`；
   - 若循环回边回到 `popStore.getParent()`，会以 `FullBlock == true` 从块首扫描至 `popStore`（若 `popStore` 之前存在未忽略的读则拒绝，否则在 `popStore` 的全宽写处自然终止）；
   - 上限调整为 `MaxDeadBlocks = 512`、`MaxDeadInsts = 65536`（超限仍保守返回 `false`）。
4. **穿透无读纯叶内部函数**：在模块级或 `FunctionProcessor` 内提供辅助 `isLeafInternalWithoutRegisterRead(const llvm::Function &callee, llvm::StringRef reg)`：仅当 `callee` 非声明、无任何非 helper `CallBase`（含间接调用）、无 `InlineAsm`、指令数 ≤ 64 且无任何对 `reg` 的 `LoadInst`/`notdec.partial_read.*` 时，允许 `isRegisterDeadAfter` 跳过该调用继续扫描（若读了 `reg` 或非纯叶仍保守返回 `false`）。
5. 给 `isRegisterDeadAfter` 增加可选参数 `const llvm::SmallPtrSetImpl<const llvm::LoadInst *> *ignoredReads = nullptr`，供改进 3 的共归纳不动点使用。

### 4.2 改进 2：识别 16 字节 `x86_fp80`（`long double`）双 `push` + `fstpt (%rsp)` 槽

新增 `identifyFp80DoublePushPads()`（在 `FunctionProcessor::run()` 中于 `identifyProloguePad()` 之后、`identifyClobberedCallsitePads()` 之前调用）：
1. 在单个 `BasicBlock` 内用局部 SP 跟踪（同 `identifyClobberedCallsitePads`）识别严格连续的两条 8 字节非 volatile/非 atomic 栈顶 `push`：
   - `storeHigh` 写 `inttoptr(sp_1)`（`delta = d0 - 8`，紧邻 `@RSP` 写步长 `-8`）；
   - 中间允许无 `@RSP` 写、无非 helper 调用、无重叠 `[d0 - 16, d0)` 的内存读/写、无 `< d0` 出栈区指针逃逸的指令；
   - `storeLow` 写 `inttoptr(sp_2)`（`delta = d0 - 16`，紧邻 `@RSP` 写步长 `-8`）；
   - 中间同上限制后紧跟 `fpStore`：非 volatile/非 atomic `StoreInst`，值类型满足 `storeSize == 10 && (ty->isIntegerTy(80) || ty->isX86_FP80Ty())`，写 `inttoptr(sp_2)`（`delta = d0 - 16`，覆盖 `[-16, -6)`，高 6 字节 `[-6, 0)` 为 x86-64 SysV `long double` ABI padding）。
2. 将 `deltas` 平移至 `d0 == 0`（`storeHigh` 在 `-8`，`storeLow` 与 `fpStore` 在 `-16`），调用参数化后的前向验证 `validateForwardLayout(fpStore, shifted, verifiedReclaims, /*initialDelta=*/-16, /*padLow=*/-16, /*padHigh=*/0, /*isFp80Pair=*/true, ...)`:
   - 保护区间为 `[-16, 0)`（调用前不得有重叠 `[-16, 0)` 的 `load`/`store`，不得有 `< 0` 逃逸）；
   - 到达真实 `CallBase` 时校验 `currentDelta <= -16 && (-currentDelta) % 8 == 0`（`long double` 槽下方/上方均可能有其它实参，因此 `verifyReclaim` 对 `isFp80Pair=true` 在 `delta >= 0` 时即视为 16 字节槽已完整回收，且回收过程中重叠 `[-16, 0)` 的读必须是精确位于 `-16` 或 `-8` 的 8 字节死 `pop`）；
   - 校验 `slotHasOnlyVerifiedReaders` 对 `storeHigh` 与 `storeLow` 均成立，且两条 store 均未已在 `PadPushSet`/`CallsitePadPushes`/`ProloguePadPush`/`PendingClobberedPushes` 中。
3. 通过后：将 `storeHigh` 与 `storeLow` 均加入 `PendingClobberedPushes`（`Summary.ClobberedPadPushesFound += 2`），并将其（若为 `LoadInst`）记录到 `Fp80ErasedPushLoads`（供改进 3 在不动点中忽略已消除的 load）；**注意在 `applyRewrites()` 中必须先删除 `PendingClobberedPushes` 中的全部 `StoreInst`，再对收集到的 `value`/`pointer` 调用 `RecursivelyDeleteTriviallyDeadInstructions`**，避免因 CSE 共享的 `load @REG`（如 `bb_b248` 的 `%R10`、`bb_9337` 的 `%R11`）在删第一条 store 时仍有 1 个 user 而残留。

### 4.3 改进 3：模块级内部 callee 必调标准外部函数 clobber 摘要（`MustCallExternal`）

在 `runNativeStackPadSlotPhase()`（`NativeStackPadSlot.cpp:2885-2952`）中，计算 `llvm::SmallPtrSet<const llvm::Function *, 32> mustCallExternal` 并传入 `FunctionProcessor`：
1. 候选内部函数 `F` 须满足：非声明、非空、非 `isNonStandardAbiStub(F.getName())`、函数体中无 `InlineAsm`（遍历 `CallBase::isInlineAsm()`）、至少含 1 条 `ReturnInst`。
2. 最小不动点迭代（最多 8 轮，严格单调）：对每个尚未入集的 `F`，从所有 `ReturnInst` 反向做有界 CFG 搜索（`MaxBlocks = 128`，`MaxInstructions = 32768`，超限返回 `false`）：
   - 遇到非 helper `CallBase`：若 `isStandardExternalClobber(*call)` 或 `(callee != nullptr && mustCallExternal.count(callee) != 0)`，则该路径终止并置 `sawExternal = true`；否则继续沿该路径向回搜（允许穿透后继调用找到支配 `ret` 的前序标准外部调用，如 `O2/date FUN_9380` 中的 `call @fwrite`）；
   - 任意路径走到无前驱入口块仍未停止 → 返回 `false`；
   - 全部路径均被外部调用屏障截断且 `sawExternal == true` → 将 `&F` 加入 `mustCallExternal`。
3. 在 `hasPureExternalClobber()`（`NativeStackPadSlot.cpp:1493-1503`）中：遇到非 helper `CallBase` 时，若 `isStandardExternalClobber(*call)` 或 `(callee != nullptr && MustCallExternal.count(callee) != 0)`，均视为有效外部 clobber 屏障并终止该路径（`sawClobber = true`）。注：保留对纯内部无外部调用函数（如 `testClobberedPadInternalCallKept`）的严格拒绝，完整保护 `-fipa-ra`。

### 4.4 改进 4：外部调用 outgoing 回收 `pop %reg` 与补位 `push %reg` 共归纳不动点

在 `identifyClobberedCallsitePads()` 中，将原单遍扫描升级为“候选收集 + 共归纳收缩不动点”：
1. **收集候选外部 outgoing 回收 `pop`（`CandPops`）**：
   - 对每条标准外部调用 `C`（`isStandardExternalClobber(*C)`），从 `C->getNextNode()` 起做局部 SP 前向跟踪（初始 `delta = 0`，最多穿透 2 跳无条件分支，遇非 helper 调用 / `ret` / 条件分支 / 未跟踪 `@RSP` 写即停）：
   - 识别紧邻的 `pop %reg` 序列（8 字节单用 `load [sp+off]` → 同块位于其后的 `store i64 %load, ptr @REG` + `@RSP += 8`，中间允许非 SP 内存/寄存器指令，如 `O3/stat bb_a769` 与 `O2/stat bb_9213` 在两次 `pop` 间夹 `mov -0x478(%rbp),%rsi`），直到累计回收 `totalReclaim >= 16 && totalReclaim % 16 == 0`（如 `+16`）；
   - **前置 outgoing 区校验（关键护栏）**：从 `C` 反向有界遍历 CFG（`MaxPreBlocks = 32`、`MaxPreInsts = 1024`，遇环/入口不足 `totalReclaim`/非 helper 调用/正步长或未跟踪 `@RSP` 写即整体拒绝该 `C`），验证：
     - 每一条到达 `C` 的路径在 `C` 之前都通过负步长 `@RSP` 调整分配了至少 `totalReclaim` 字节（证明 `[sp_call, sp_call + totalReclaim)` 确属 `C` 的 outgoing 区而非上层帧/保存槽）；
     - 对该调用点每个候选 `pop %reg`（位于偏移 `off ∈ [0, totalReclaim)`）：须满足 `isClobberEligibleRegister(reg)`（非返回、非 callee-saved、非 SP）、未被 `PrologueSaveSlots` 豁免、且在所有到达 `C` 的路径上，偏移 `off` 处不存在“来自同一寄存器 `%reg` 的非补位 `push`”（允许未初始化的 `sub $K,%rsp`、常量、其它寄存器或已在 `PadPushSet`/`PendingClobberedPushes` 中的补位 push）。
2. **收集候选补位 `push %reg`（`CandPushes`）**：
   - 同现有 `maybeIdentifyClobberedPush()` 检查形态、`isClobberEligibleRegister`、单用 `load @REG`、同块无写，**暂不**要求 `hasPureExternalClobber`，先检查 `validateForwardLayout` + `verifyReclaim`（允许把 `CandPops` 中的 `pop` 视作待确认的死回收 `pop`）+ `slotHasOnlyVerifiedReaders`。
3. **共归纳收缩不动点（最多 16 轮，单调收缩直至收敛）**：
   - 初始 `ActivePops = CandPops`、`ActivePushes = CandPushes`；
   - 每轮：
     1. 令 `ignoredReads = { p.Load | p ∈ ActivePushes } ∪ Fp80ErasedPushLoads`；移除 `ActivePops` 中任意 `!isRegisterDeadAfter(*q.RegStore, q.Reg, &ignoredReads)` 的项；
     2. 令 `ignoredWrites = { q.RegStore | q ∈ ActivePops }`；对每个 `p ∈ ActivePushes`，校验：
        - `hasPureExternalClobber(*p.Load, p.Reg, &ignoredWrites)` 为真（扫描时跳过 `ignoredWrites` 中的 `StoreInst`，继续向回走到紧邻的外部调用 `C`）；
        - `validateForwardLayout` + `verifyReclaim`（仅接受 `ActivePops` 中的 `pop` 或独立满足 `isRegisterDeadAfter(..., &ignoredReads)` 的 `pop`）+ `slotHasOnlyVerifiedReaders` 仍成立；
        任一失败则从 `ActivePushes` 移除 `p`。
   - 收敛后：
     - 所有存活 `p ∈ ActivePushes` 加入 `PendingClobberedPushes`（`Summary.ClobberedPadPushesFound += 1`）；
     - 所有存活 `q ∈ ActivePops` 加入 `PendingClobberedReclaims`（在 `applyRewrites()` 中若尚未被 `PendingReclaims` 改写，则删除 `q.RegStore` 与 `q.Load` 并清理死 `pointer`，保留 `@RSP += 8`，计数 `Summary.ReclaimLoadsRewritten += 1`）。

### 4.5 新增单元测试规格（`tests/native_stack_pad_slot_test.cpp`）

补充 7 组针对性正/负例单测并接入 `main()`：
1. **正例 1（`testClobberedFp80DoublePushEliminated`）**：动态 `alloca` 后 `push %r10; lea; push %r10`（复用同一条 CSE `load @R10`）+ `store i80 %st0, [rsp]` + `call @__snprintf_chk` + `pop %rcx; pop %rsi`（`RSI` 随后覆写、`RCX` 随后经 `partial_write.i64.i32` 0+32 覆写）→ `ClobberedPadPushesRewritten == 2`、`countLoadsOf(R10) == 0`、`store i80` 与全部 `@RSP` 算术保留、IR verify 通过。
2. **负例 1（`testFp80DoublePushObservedBeforeFpStoreKept`）**：两条 `push %r10` 之间或 `store i80` 之后存在对 `[-8, 0)` 的额外 `load`（非死 `pop`）→ 必须保守拒绝，`ClobberedPadPushesRewritten == 0`、`countLoadsOf(R10) == 1`。
3. **正例 2（`testClobberedPadInternalMustCallExternal`）**：内部函数 `@wrapper` 在所有返回路径上均调用外部 `@fwrite`（后可再调另一内部函数），调用者在 `@wrapper` 后 `push %r10; push 0; call @__snprintf_chk; add 16,%rsp`（含条件分支菱形 `cmove`）→ `ClobberedPadPushesRewritten == 1`、`countLoadsOf(R10) == 0`。
4. **负例 2（`testClobberedPadInternalPartialExternalKept`）**：内部函数 `@maybe_ext` 仅在一条分支调用 `@fwrite`、另一条分支直接 `ret` → `MustCallExternal` 不得命中，`ClobberedPadPushesRewritten == 0`、`countLoadsOf(R10) == 1`。
5. **正例 3（`testClobberedPadCoinductiveReclaimPopCycle`）**：还原 `O3/stat` 互锁循环：`call @ext_setup` 进入循环，`bb1`: `push %r8; push 0; call @__snprintf_chk; pop %r9; pop %r10; br loop`，`bb2`: `push %r9; push 0; call @__snprintf_chk; pop %rdi; mov ...,%rdi; pop %r8; br loop`（并含 `unreachable` default 分支与叶函数 `mbszero`）→ 两条补位 `push` 与回收 `pop` 均被消除，`countLoadsOf(R8) == 0`、`countLoadsOf(R9) == 0`。
6. **负例 3（`testCoinductiveReclaimPopSameRegSaveKept`）**：`push %r8; push 0; call @__snprintf_chk; pop %r9; pop %r8; load @R8`（同寄存器保存恢复或存在真实非补位读）→ 必须保守保留，`ClobberedPadPushesRewritten == 0`、`countLoadsOf(R8) >= 1`。
7. **负例 4（`testClobberedPadLoopBackedgeRealWriteKept`）**：循环入口经外部调用 clobber `@RCX`，但循环回边上存在非 `pop` 真实写入 `store i64 42, ptr @RCX` 到达 `push %rcx` → 必须保守拒绝，`ClobberedPadPushesRewritten == 0`、`countLoadsOf(RCX) == 1`（显式固化 `bb_bdc0`/`bb_9434` soundness 护栏）。

---

## 5. 分级验收计划

1. **工单内轻量验收（`dsh` 执行）**：
   - `ninja -C build native_stack_pad_slot_test` 退出 0；
   - `./build/bin/native_stack_pad_slot_test` 退出 0；
   - 禁止 `dsh` 重链 `notdec-native-llvm`、跑全量 `ctest` 或执行 `git commit`。
2. **Reviewer 独立审计与里程碑验收**：
   - 审读完整 `git diff`，独立复跑 `native_stack_pad_slot_test`、`native_register_stack_test`、`native_register_demand_test`、`native_register_interface_test`；
   - 在 `$WT` 增量编译 `notdec-native-llvm`，运行复现命令增量重跑全部 7 个目标 case（`O2/O3` 的 `stat`、`test`、`[` 与 `O2/date`，`--start-stage stack-frame-rewrite`），核对 `reads` 指标显著下降（预期 `O2/date` `54→0`，`O3/stat` `115→15`，`O3/test`/`[` `126→26`，`O2/stat` `103→30`，`O2/test`/`[` `104→32`，合计下降 ≥ 560 条）、`unknown=0`、`poison=0`、LLVM 22 `llvm-as` + `opt -passes=verify` 全过；
   - 抽检 `O3/stat FUN_9450`、`O2/stat FUN_8070`、`O2/date FUN_d7f0`/`FUN_66f0` 终态 IR 语义，确认 `store i80`、真实实参（`&count`、`prec`、`width`、6 个 `%s` 实参）与 `@RSP` 算术完整无损；
   - 回归验证 `fortune` x86_64/i386 与 `Os/dd`、`Os/printf` 无回退。


---

## 6. 执行、审计与验收记录

### 6.1 工单委派与两轮审计闭环

- **Worktree / 分支**：`worktrees/NotDec-bin2llvm1`（分支 `fix/test-stat-date-clobber-cluster`，基于 `main` `2f32094`）。
- **工单 1（`dsh` 会话 `session-b9f09c56-2fa9-4e7a-9772-6f2ed602764d`，`exit=0`，`completed`）**：
  - 在 `lib/passes/stack/NativeStackPadSlot.cpp` 实现 4 项增强（`isRegisterDeadAfter` 位掩码覆写/`unreachable`/无读循环 worklist/纯叶无读穿透、`identifyFp80DoublePushPads` + `applyRewrites` 先删 store 后清死值、模块级 `MustCallExternal` 最小不动点、`identifyClobberedCallsitePads` 外部 outgoing 回收 `pop` 与补位 `push` 共归纳收缩不动点）；
  - 在 `tests/native_stack_pad_slot_test.cpp` 新增第 4.5 节 7 组单测。
- **Reviewer 强制二次审计与实测纠偏（发现 3 处收口项）**：
  1. `identifyFp80DoublePushPads()` 向 `Fp80ErasedPushLoads` 登记 `pushLoad` 时未校验其全部 users 均属于 `{high, low}`（若存在第 3 个 live user，删双 store 后该 load 依然存活，不能忽略）；
  2. `O2/stat` 初测残留 `R9=20`（而 `O2/test` 已清零），定位为 `bb_9213` 前向穿透叶函数 `FUN_6860`（`mbszero`）后命中标准 ISO C99/POSIX 函数 `wcrtomb`（3 参），尚未登记于 `lib/abi/NativeExternalPrototype.cpp`；
  3. `O2/date` 初测残留 `R10=54`，定位为 `FUN_d7f0` 无动态 `alloca`，`slotHasOnlyVerifiedReaders()` 按全局 `LoadsBySlot[entry_sp - 2384]` 匹配到了其它调用点（`bb_1059e`/`bb_107ee`）先各自 `push` 覆写后再 `pop` 的同偏移 load，未验证 `padStore` 是否能不经覆写到达该 load。
- **工单 2（`dsh` 会话 `session-bd1d43cf-e58f-4a22-844e-4afd2db9ebfc`，`exit=0`，`completed`）**：
  - 在 `lib/passes/stack/NativeStackPadSlot.cpp` 补齐 `Fp80ErasedPushLoads` 全 user 守卫与 `canStoreReachLoadWithoutOverwrite()` 有界反向可达性检查；
  - 在 `lib/abi/NativeExternalPrototype.cpp` 补充标准原型 `{"wcrtomb", {3, false, false}}`；
  - 在 `tests/native_stack_pad_slot_test.cpp` 追加 2 组单测（`testClobberedPadReusedSlotOverwrittenAtOtherCallsite`、`testFp80DoublePushSharedLoadWithLiveThirdUserKeptSafe`）。

### 6.2 单元测试与回归验证

- **单元测试（全绿，退出码 0）**：
  - `native_stack_pad_slot_test`（含新增 9 组正/负例单测）— `passed`
  - `native_register_stack_test` — `passed`
  - `native_register_demand_test` — `passed`
  - `native_register_interface_test` — `passed`
- **`fortune` 双架构回归**：
  - `fortune x86_64`：`reads=0`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过；
  - `fortune i386`：`reads=11`（与基线一致，无回退），LLVM 22 `llvm-as` + `opt -passes=verify` 通过。

### 6.3 复现命令指标对比与真实 IR 语义抽检

增量验收运行目录：`/sn640/NotDec-bin2llvm-Bench/runs/repro-clobber-cluster-wave3-fix2`（`--compiler gcc13 --opts O0,O2,O3,Os --cases stat,test,[,date,dd,printf --start-stage stack-frame-rewrite`），全部 24/24 case `ok=24`、`verify_ok=24`、`unknown=0`、`poison=0`、0 项回退：

| Case | 基线 (`1b4d63b`) reads | 修复后 reads | 变化 | 残留明细 | LLVM 22 verify |
|---|---:|---:|---:|---|---|
| `gcc13/O2/stat` | 103 (`R11=33 R8=20 R9=20 RCX=30`) | **30** | **-73** | `RCX=30`（`bb_9434` 保守保留） | **OK** |
| `gcc13/O3/stat` | 115 (`R10=20 R11=20 R8=30 R9=30 RCX=15`) | **15** | **-100** | `RCX=15`（`bb_bdc0` 保守保留） | **OK** |
| `gcc13/O2/test` | 104 (`R11=22 R14=2 R8=30 R9=20 RCX=30`) | **32** | **-72** | `RCX=30, R14=2` | **OK** |
| `gcc13/O3/test` | 126 (`R10=30 R11=20 R8=20 R9=30 RCX=15 RSI=11`) | **26** | **-100** | `RCX=15, RSI=11` | **OK** |
| `gcc13/O2/[` | 104 (`R11=22 R14=2 R8=30 R9=20 RCX=30`) | **32** | **-72** | `RCX=30, R14=2` | **OK** |
| `gcc13/O3/[` | 126 (`R10=30 R11=20 R8=20 R9=30 RCX=15 RSI=11`) | **26** | **-100** | `RCX=15, RSI=11` | **OK** |
| `gcc13/O2/date` | 54 (`R10=54`) | **0** | **-54** | **0** | **OK** |
| **7 目标 case 合计** | **732** | **161** | **-571 (-78.0%)** | `RCX=135` + 无关 `RSI/R14=26` | **7/7 OK** |
| `gcc13/Os/dd`（附带改善） | 2 (`RCX=2`) | **0** | **-2** | **0** | **OK** |

**真实 IR 语义抽检结论**：
- `O3/stat FUN_9450`：
  - `bb_a6e4` 的补位 `push %r8` 与死回收 `pop %r9; pop %r10` 全部消除，保留 `%388 = add i64 %RSP, -16; store i64 &count, [RSP-16]; call @__snprintf_chk(...)` 及完整 `@RSP` 算术；
  - `bb_b248` 的两条 `push %r10` 垃圾写全部消除，完整保留 `%576 = add i64 %RSP, -16; store i80 %st0, [RSP-16]; call @notdec.x87.pop()`；
  - `bb_b25b`/`bb_b2b1` 的补位 `push %r11`/`push %r9` 消除，所有真实栈实参与 `@RSP` 更新完整保留；
  - `bb_bdc0`（`RCX=15`）按 soundness 边界保守保留。
- `O2/date`：
  - `FUN_d7f0 bb_e661` 的补位 `store %R10` 消除，完整保留 5 个真实栈槽实参 store + `R9` 第 1 变参 + `call @__snprintf_chk(..., 100, 2, 100, 90696, %R9)`；
  - 假返回值传播链彻底切断：`FUN_66f0` 签名由 `{ i64, i64 }` 恢复为 `define internal i64 @FUN_66f0(i64, i64, i64, i64)`，`FUN_92a0` 签名由 `{ i64 }` 恢复为 `define internal void @FUN_92a0(i64, i64, i64)`，全部 54 条 `R10` 读归零。
