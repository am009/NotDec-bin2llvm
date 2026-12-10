# 20261210-02 Coreutils FS_OFFSET.entry.gap_read 残留（wave3 全量新 binary）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：`%FS_OFFSET.entry.gap_read = load i64, ptr @FS_OFFSET` 单条残留，终结 sink 为 `address`，kind=`entry`
- **受影响范围**：12 个 case 各恰好 1 条 `FS_OFFSET` 读（共 12 条）：`O0/comm`(sole)、`O2/comm`(sole)、`O2/du`、`O2/who`、`O3/comm`(sole)、`O3/du`(sole)、`O3/tsort`(sole)、`O3/who`(sole)、`Os/comm`(sole)、`Os/du`、`Os/tsort`、`Os/who`；其中 7 个 case 仅剩此 1 条读。注：wave1 的 `20261209-06` 同类日志针对 smoke-14 的 wc/printf，wave3 中 wc/printf 已无 FS_OFFSET 残留，本类为新 binary 上同症状再现（与旧类是否同根由 Reviewer trace 判断）。
- **建议分支名**：`fix/fs-offset-entry-gap-wave3`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O0/comm` 的 `audit.txt`：

```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1
  units: FS_OFFSET=1
```

Dispatcher 代表 trace（只读，未做根因分析）：

```text
$ TOOL O0/comm/out.ll --register-read-audit --register-read-trace 'FUN_303c:%FS_OFFSET.entry.gap_read'
FUN_303c:FS_OFFSET.entry.gap_read FS_OFFSET[0:64] kind=entry unobserved=false survival=
  [address]
    FUN_303c:unique_6b00_826
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O0/comm/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_303c:%FS_OFFSET.entry.gap_read'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0 --cases comm \
  --run-id repro-fs-offset-wave3 --jobs 1 --start-stage stack-frame-rewrite
```


---

## 3. Reviewer 根因分析

逐一核查 wave3 全量中全部 12 个受影响 case（`O0/comm`、`O2/comm`、`O2/du`、`O2/who`、`O3/comm`、`O3/du`、`O3/tsort`、`O3/who`、`Os/comm`、`Os/du`、`Os/tsort`、`Os/who`）的 `out.ll`、原始 stripped 二进制反汇编（`objdump -d` 对照 `.debug-carrier` 符号表）及各 stage `.bc` 快照（`000-instcombine-before.bc` / `001-stack-frame-rewrite-after.bc` / `002-local-register-ssa-after.bc`）。

12 条 `FS_OFFSET.entry.gap_read` 全部源自 `add i64 %FS_OFFSET.entry.gap_read, 40`（即 x86-64 glibc 栈保护 canary 槽 `fs:0x28`），且与 wave1 `20261209-06` 的三处盲区**不同根**，均属于 `NativeStackCanaryCleanup`（`lib/passes/stack/NativeStackCanaryCleanup.cpp`）的两类独立盲区，**不涉及 `Arch2.md` 分析阶段增减**（属纯 Bug 修复）：

### 根因 A（6 个 case / 6 条读）：尾声 canary 检查后紧跟外部尾调用（`O2/O3/Os du::print_size`、`O2/O3/Os who::who`）

- **受影响函数**：
  - `O2/du @FUN_120e0`、`O3/du @FUN_142d0`、`Os/du @FUN_e22b`（均为 `print_size`，原二进制 `fs:0x28=2, chk_fail=1, ret=0`）
  - `O2/who @FUN_9020`、`O3/who @FUN_97d0`、`Os/who @FUN_74e4`（均为 `who`，原二进制 `fs:0x28=2, chk_fail=1, ret=0`）
- **二进制与 IR 形态**（以 `001-stack-frame-rewrite-after.bc` 为准）：
  - 尾声均为标准 `mov -0x38(%rbp), %rax; sub %fs:0x28, %rax; jne __stack_chk_fail`，随后成功块恢复 callee-saved 寄存器并执行外部尾调用：
    - `du`：成功块立即覆写 `@RAX` 后 `tail call void @fflush_unlocked()`；仅算术标志 `@CF/@OF/@SF/@ZF/@PF` 到达尾调用。
    - `who`：成功块不覆写 `@RAX` 直接 `tail call void @free()`；`@RAX` 与 `@CF/@OF/@SF/@ZF/@PF` 均到达尾调用。
  - `eraseStackCanaryPredecessor`（`NativeStackCanaryCleanup.cpp:1686-1929`）成功识别并移除了 `__stack_chk_fail` 检查边，但在清理 diff 寄存器/标志写回时调用 `registerStoreIsDeadAfterCheck`（`:1502-1578`）：该函数遇到任何 `!isIgnorableHelperCall(*call)` 的 `CallBase` 直接保守返回 `false`（`:1516-1520`、`:1547-1551`），因此拒绝删除到达 `tail call @fflush_unlocked()` 的标志写回及到达 `tail call @free()` 的 `@RAX`/标志写回。
  - 这导致 `savedLoad` 在 `:1904` 仍非 `use_empty()`，从而跳过序言 canary 保存的配对删除；后续 `local-register-ssa` + `register-interface-rewrite` 消除死掉的尾声 `savedLoad` 后，序言保存沦为孤儿，但函数内另有动态栈数组/指针运算（如 `du` 中 `RBX` 递减指针、`who` 中 `R12*8 + frame`）触发 `orphanCanaryStoreIsSafe` 中的 `pointerDerivesFromAlloca` 兜底拒绝，最终残留 1 条 `FS_OFFSET` 读。
- **源码根因**：
  - `registerStoreIsDeadAfterCheck`（`:1502-1578`）未区分普通内部/间接调用与遵循模块 ABI 的**外部函数声明调用**：
    1. 算术标志寄存器（`isFlagRegisterName`：`SF`/`PF`/`CF`/`OF`/`ZF`/`AF`）在 x86/x86-64 标准 ABI 下既不是外部函数输入，又会被调用 clobber，遇到外部函数声明调用时前序标志写必死；
    2. 对 `lookupNativeExternalPrototype(defaultNativeExternalPrototypes(), callee->getName())` 命中的**已知非变参默认 ABI 外部原型**（如 `free`：`FixedArgs=1, VarArg=false, ParamSlots={}, CallingConvention=""`），若 `regGlobal` 不在模块 `NativeAbiSpec::Inputs` 中且在 `NativeAbiSpec::Effects` 中标记为 `KilledByCall`（如 x86-64 SysV `RAX`、i386 cdecl `EAX`），则该外部调用既不读该寄存器又会 clobber 它，前序 canary diff 写回必死。

### 根因 B（6 个 case / 6 条读）：无返回函数中的 GCC `UNSPEC_SP_SET` 孤儿序言 canary 保存（`O0/O2/O3/Os comm::compare_files`、`O3/Os tsort::main`）

- **受影响函数**：
  - `O0/comm @FUN_303c`、`O2/comm @FUN_5f70`、`O3/comm @FUN_60c0`、`Os/comm @FUN_53a3`（均为 `compare_files`，原二进制 `fs:0x28=1, chk_fail=0, ret=0`）
  - `O3/tsort @main`、`Os/tsort @main`（原二进制 `fs:0x28=1, chk_fail=0, ret=0`）
- **二进制与 IR 形态**（对照 `docs/MatchingCompiler.md` 与 `gcc -O0/-O2 -fstack-protector-strong` ground truth）：
  - 这 6 个函数所有退出路径均走向 `exit`/`abort`/`__assert_fail`/noreturn `error(1, ...)`，原二进制本身**没有任何 `ret` 指令或 `__stack_chk_fail` 调用**；但 GCC `-fstack-protector-strong` 因函数内存在局部栈数组/取址局部变量，仍在入口块固定发射单条 `stack_protect_set_1_di`（`UNSPEC_SP_SET`）指令序列：
    ```asm
    movq %fs:0x28, %rax
    movq %rax, -0x38(%rbp)
    xorl %eax, %eax
    ```
  - 在 `001-stack-frame-rewrite-after.bc` 入口块中一一对应为：
    ```llvm
    %FS_OFFSET = load i64, ptr @FS_OFFSET
    %addr = add i64 %FS_OFFSET, 40
    %ptr = inttoptr i64 %addr to ptr
    %canary = load i64, ptr %ptr
    store i64 %canary, ptr @RAX
    store i64 %canary, ptr %notdec_stack.native.ptr...
    ... (CF/OF=0) ...
    call void @notdec.partial_write.i64.i32(ptr nonnull @RAX, i32 0, i64 0)
    store i64 0, ptr @RAX
    ```
  - 此处 `%canary` 恰有 2 个使用者（`@RAX` 写回与 `%notdec_stack.native` 槽写回），且 `@RAX` 紧接着被 `xor %eax, %eax` 立即清零（不泄露 canary）；整个函数只有这 1 条 confirmed TLS canary load，无 `__stack_chk_fail`，也无任何指向该 canary 槽的定偏移读或取址。
  - 但函数正因为有动态索引的局部数组（如 `comm` 的 `all_line[i][j]`、`tsort` 的 `frame+104 + idx`）才触发了 `-fstack-protector-strong`，导致通用 `orphanCanaryStoreIsSafe`（`:2288-2367`）因 `pointerDerivesFromAlloca` 保守拒绝，无法识别这是无尾声检查的编译器 `UNSPEC_SP_SET` 孤儿序言保存。

---

## 4. 修复规划与 Soundness 护栏

### 4.1 允许修改的文件白名单

- `lib/passes/stack/NativeStackCanaryCleanup.cpp`（精确修改区间：顶部 `#include` `:1-15`、`:1490-1580`、`:1686-1975`、`:2285-2530`）
- `tests/native_register_stack_test.cpp`（在末尾新增正/负例单元测试并在 `main()` 注册）

### 4.2 具体改动规格

1. **修复 A（`registerStoreIsDeadAfterCheck` 识别遵循 ABI 的外部调用 clobber）**：
   - 引入 `#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"`。
   - 在 `runNativeStackCanaryCleanup`（`:2506-2528`）中保留 `std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module)`，并将 `const NativeAbiSpec *abiPtr = abi ? &*abi : nullptr` 透传给 `eraseStackCanaryChecks` → `eraseStackCanaryPredecessor` → `registerStoreIsDeadAfterCheck`。
   - 新增辅助函数 `externalCallKillsRegisterWithoutReading(const llvm::CallBase &call, const llvm::GlobalVariable &regGlobal, const NativeAbiSpec *abi)`：
     - 仅限直接调用外部声明（`callee != nullptr && callee->isDeclaration()`），排除 `__stack_chk_fail` / `__stack_chk_fail_local`；
     - 若 `isFlagRegisterName(regName)`（`SF`/`PF`/`CF`/`OF`/`ZF`/`AF`，不含 `DF`）则返回 `true`；
     - 否则要求 `abi != nullptr`、命中 `lookupNativeExternalPrototype(defaultNativeExternalPrototypes(), callee->getName())`、且 `!proto->VarArg && proto->ParamSlots.empty() && proto->CallingConvention.empty()`，并且 `regName` 不在 `abi->Inputs`（按 `NativeAbiStorageKind::Register` 匹配）而在 `abi->Effects` 中存在 `NativeAbiEffectKind::KilledByCall` 条目，才返回 `true`。
   - 在 `registerStoreIsDeadAfterCheck` 的 `checkBlock` 扫描循环（`:1516-1520`）中，若 `externalCallKillsRegisterWithoutReading` 为 `true` 直接 `return true`；在 `successBlock` worklist 扫描循环（`:1547-1551`）中，若为 `true` 则设 `overwritten = true; break;`。
   - **Soundness 护栏**：
     - 间接调用、有函数体的内部调用、未知外部调用的非标志寄存器、**所有变参外部调用（如 `printf`/`error` 读 `AL`/`RAX`）**、以及 ABI 输入寄存器（如 `RDI`/`RSI`）一律保守返回 `false`；
     - 仅当 `remainingSavedLoad->use_empty()` 成立时才删除序言 canary 保存。

2. **修复 B（`eraseOrphanPrologueCanaryStores` 严格匹配 GCC `UNSPEC_SP_SET` 孤儿序言保存）**：
   - 保持现有通用 `orphanCanaryStoreIsSafe` 逻辑与保守护栏**完全不变**（确保 `phi_dynamic_orphan` 等无 `UNSPEC_SP_SET` 特征的负例单测继续保守保留）。
   - 在 `eraseOrphanPrologueCanaryStores` 中：
     - 先统计 `confirmedCanaryLoadCount`（`tlsLoads` 中满足 `findTlsCanaryAddress(*load).has_value()` 的条目数，避免把同函数内的 `errno` 等其他 `FS_OFFSET` 访问计入 canary load）；
     - 透传 `stackPointerRegister`；
     - 当 `orphanCanaryStoreIsSafe` 返回 `false` 时，仅在 `matchGccOrphanPrologueCanaryStore(store, *tlsLoad, *slot->first, slot->second, size, stackPointerRegister, confirmedCanaryLoadCount)` 返回非空 `StoreInst *scratchRegStore` 时，才安全删除该序言保存与立即被清零的 `scratchRegStore`（注意使用 `WeakTrackingVH` 或循环后统一删除，避免在遍历 `stores` 时失效指针）。
   - `matchGccOrphanPrologueCanaryStore` 的全部必要条件（缺一不可，严格遵守 `docs/MatchingCompiler.md` 固定模式匹配原则）：
     1. `confirmedCanaryLoadCount == 1`（全函数仅此 1 处 TLS stack-guard load，杜绝任何未消除的尾声检查）；
     2. `store.getParent() == &function.getEntryBlock()`（位于入口块序言）；
     3. 全函数无 `__stack_chk_fail` / `__stack_chk_fail_local` 调用；
     4. `tlsLoad` 恰有 2 个使用者：`&store` 与同在入口块内的非 volatile/非 atomic `StoreInst *scratchRegStore`，且 `scratchRegStore` 全宽写入非标志、非栈指针寄存器全局 `@REG`（`storeOverwritesRegisterGlobal(*scratchRegStore, *regGlobal)`）；
     5. 从 `std::next(scratchRegStore->getIterator())` 起在入口块内向后扫描（上限 16 条指令，允许跳过 `&store`、允许写常量 `0` 到 `@REG` 的 `notdec.partial_write`、允许 `isIgnorableHelperCall` 及无关标志写回；禁止任何读 `@REG`、非 helper 调用、非全宽/非零覆盖 `@REG` 或 terminator），必须命中全宽写入常量 `0` 到 `@REG` 的 `store`（即 `xor %reg32, %reg32`）；删除 `scratchRegStore` 时**完整保留** `xor %reg32, %reg32` 的清零指令与标志写回，不影响后续复用 `%eax == 0` 的语义；
     6. 新增 `orphanCanarySlotHasDirectUseOrEscape(function, frame, slotOffset, size)` 必须返回 `false`：检查全函数无任何活跃 `LoadInst` 经定偏移（含 `PHINode`/`SelectInst` 逐分支定偏移）重叠 `[slotOffset, slotOffset + size)`，且无 `PtrToIntInst`、`CallBase` 实参（排除 `native_frame.keep`）、指针 `StoreInst` 值或指针 `ReturnInst` 值的定偏移落入 `[slotOffset, slotOffset + size)`。

### 4.3 单元测试规格（`tests/native_register_stack_test.cpp`）

新增 2 组测试函数（正例 + 负例）并在 `main()` 注册：
1. `testStackCanaryTailCallExternalClobbersFlagsAndScratchRegister()`：
   - 正例 1（`du` 形态）：尾声 `sub %fs:0x28, %rax` 写 `@RAX`/`@CF`/`@OF`/`@SF`/`@ZF`/`@PF`，成功块覆写 `@RAX` 后 `tail call void @fflush_unlocked()` → 检查、标志写、`@RAX` 写、序言保存与 `FS_OFFSET` load 全部清除。
   - 正例 2（`who` 形态）：尾声 `sub %fs:0x28, %rax` 写 `@RAX`/`@CF`/`@OF`/`@SF`/`@ZF`/`@PF`，成功块不覆写 `@RAX` 直接 `tail call void @free()` → 检查、`@RAX` 写、标志写、序言保存与 `FS_OFFSET` load 全部清除。
   - 负例 1（变参外部调用）：成功块不覆写 `@RAX` 直接 `tail call void @printf()`（`VarArg == true`）→ `@RAX` 写与序言保存必须保守保留。
   - 负例 2（未知外部调用未覆写 `@RAX`）：成功块不覆写 `@RAX` 直接 `tail call void @unknown_ext_fn()` → `@RAX` 写与序言保存必须保守保留。
2. `testGccPrologueZeroedOrphanCanaryCleanedDespiteDynamicLocalArray()`：
   - 正例（`comm`/`tsort` 形态）：入口块有 `load fs:0x28` → `store @RAX` → `store frame+136` → `partial_write(@RAX, 0, 0)` → `store i64 0, @RAX`，函数内有对 `frame+64 + dynamic_idx` 的活跃 `load` 及调用逃逸，且无 `__stack_chk_fail`、无第二处 `fs:0x28`、无对 `[136, 144)` 的定偏移读/取址 → 序言保存、dead `store @RAX` 与 `FS_OFFSET` load 均被清除，同时 `store i64 0, @RAX` 与动态数组访问完好保留。
   - 负例 1（无 `xor %eax, %eax` 清零，覆写为非零或缺失清零）→ 序言保存与 `FS_OFFSET` load 必须保守保留。
   - 负例 2（函数内仍有第二处 `fs:0x28` load，模拟未匹配尾声检查）→ 序言保存与 `FS_OFFSET` load 必须保守保留。
   - 负例 3（函数内存在指向 `frame+136` 的定偏移读或 `ptrtoint` 取址）→ 序言保存与 `FS_OFFSET` load 必须保守保留。

### 4.4 工单拆解与轻量分级验收

- **工单 T1**（单工单聚焦 `NativeStackCanaryCleanup.cpp` + `native_register_stack_test.cpp`）：
  - 在 `$WT`（`worktrees/NotDec-bin2llvm2`）实施修复 A、修复 B 与上述 2 组正/负例单元测试；
  - 轻量验收：仅增量编跑 `ninja -C build native_register_stack_test && ./build/bin/native_register_stack_test`（秒级完成，禁止在 `dsh` 内编链 `notdec-native-llvm` 或跑全量 `ctest`）。
  - Reviewer 强制二次审计：通读 `git diff` → 独立复跑 `native_register_stack_test` → 编出 `notdec-native-llvm` → 对全部 12 个 wave3 受影响 case 做增量重跑验收（核对 LLVM 22 verify、`--register-read-audit` 清零 12 条 `FS_OFFSET` 且无其他回归、真实 IR 语义抽检）及 `fortune` 双架构回归抽检。


---

## 5. 实施与验收记录

### 5.1 工单执行与代码审计

- **Worktree / 分支**：`worktrees/NotDec-bin2llvm2`，分支 `fix/fs-offset-entry-gap-wave3`
- **`dsh` 工单 T1**：退出码 `0`，`final.reason.kind == "completed"`（日志 `/tmp/dsh-fix-fs-offset-wave3-t1.jsonl`）。
- **白名单与 diff 审计**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`：
    1. 新增 `externalCallKillsRegisterWithoutReading` 并透传 `const NativeAbiSpec *abi` 至 `registerStoreIsDeadAfterCheck`：仅放行直接调用的外部声明（排除 `__stack_chk_fail[_local]`）；对算术标志寄存器（`SF`/`PF`/`CF`/`OF`/`ZF`/`AF`，不含 `DF`）直接判杀；对非标志寄存器严格要求命中 `defaultNativeExternalPrototypes()` 非变参默认 ABI 原型、不在 `abi->Inputs` 且在 `abi->Effects` 中标记 `KilledByCall`。间接调用、内部定义、变参外部调用（如 `printf`）与未知外部调用的非标志寄存器保持保守。
    2. 保持既有 `orphanCanaryStoreIsSafe` 与 `pointerMayOverlapFrameSlot` 原状；新增 `functionCallsStackCheckFail`、`pointerHasDirectOverlapWithFrameSlot`、`orphanCanarySlotHasDirectUseOrEscape` 与 `matchGccOrphanPrologueCanaryStore`，并在 `eraseOrphanPrologueCanaryStores` 中预统计 confirmed TLS canary load 数量并用 `WeakTrackingVH` 延迟擦除匹配的序言保存与死 scratch 寄存器写回（保留 `xor` 零清指令）。
  - `tests/native_register_stack_test.cpp`：末尾新增并注册 `testStackCanaryTailCallExternalClobbersFlagsAndScratchRegister()` 与 `testGccPrologueZeroedOrphanCanaryCleanedDespiteDynamicLocalArray()`，完整覆盖正/负例。

### 5.2 单元测试与全部 12 个 Wave3 Case 复现验收

1. **单元测试**：
   - `ninja -C build native_register_stack_test && ./build/bin/native_register_stack_test`：退出码 `0`（全部通过，含既有 `phi_dynamic_orphan` 负例与新增 2 组正/负例）。
2. **全部 12 个受影响 Coreutils Case 增量复现对比**（从 `000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`，全部经 LLVM 22 `llvm-as` 与 `opt -passes=verify` 退出码 `0`）：

| Case | 基线 reads（`FS_OFFSET`） | 修复后 reads（`FS_OFFSET`） | 其余残余 units | 指令数变化 | 全局数变化 | unknowns | LLVM 22 verify |
|---|---:|---:|---|---:|---:|---:|---|
| `gcc13/O0/comm` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 5057 → 5051 (-6) | 8 → 7 (-1) | 0 → 0 | OK |
| `gcc13/O2/comm` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 5512 → 5506 (-6) | 9 → 8 (-1) | 0 → 0 | OK |
| `gcc13/O3/comm` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 5873 → 5867 (-6) | 9 → 8 (-1) | 0 → 0 | OK |
| `gcc13/Os/comm` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 4214 → 4208 (-6) | 9 → 8 (-1) | 0 → 0 | OK |
| `gcc13/O3/tsort` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 6848 → 6842 (-6) | 8 → 7 (-1) | 0 → 0 | OK |
| `gcc13/Os/tsort` | 4 (`FS_OFFSET=1`, `RDX=3`) | **3 (`FS_OFFSET=0`)** | `RDX=3` | 4140 → 4134 (-6) | 9 → 8 (-1) | 0 → 0 | OK |
| `gcc13/O2/du` | 3 (`FS_OFFSET=1`, `R11=2`) | **2 (`FS_OFFSET=0`)** | `R11=2` | 21848 → 21842 (-6) | 11 → 10 (-1) | 0 → 0 | OK |
| `gcc13/O3/du` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 26016 → 26010 (-6) | 9 → 8 (-1) | 0 → 0 | OK |
| `gcc13/Os/du` | 5 (`FS_OFFSET=1`, `R9=1`, `RSI=3`) | **4 (`FS_OFFSET=0`)** | `R9=1 RSI=3` | 16498 → 16492 (-6) | 15 → 14 (-1) | 0 → 0 | OK |
| `gcc13/O2/who` | 2 (`FS_OFFSET=1`, `RSP=1`) | **1 (`FS_OFFSET=0`)** | `RSP=1` | 13861 → 13855 (-6) | 7 → 6 (-1) | 0 → 0 | OK |
| `gcc13/O3/who` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | （清零） | 16624 → 16618 (-6) | 7 → 6 (-1) | 0 → 0 | OK |
| `gcc13/Os/who` | 3 (`FS_OFFSET=1`, `RDX=1`, `RSP=1`) | **2 (`FS_OFFSET=0`)** | `RDX=1 RSP=1` | 11323 → 11317 (-6) | 8 → 7 (-1) | 0 → 0 | OK |

- 全部 12 个 case 的 `FS_OFFSET` 残留读从 **12 条清零至 0 条**，`@FS_OFFSET` 全局均已彻底消除；7 个 sole case 全部达到 **0 寄存器读**；12 个 case 指令数均精确减少 6 条、无任何新增 `unknown` 或其他寄存器读回归。
3. **`fortune` 双架构回归抽检**：
   - `fortune-x86_64`：`reads=0`，LLVM 22 verify OK；
   - `fortune-i386`：`reads=11`（0 条 `FS_OFFSET`/`GS_OFFSET`），LLVM 22 verify OK。

### 5.3 真实 IR 语义抽检

对 `O0/comm @FUN_303c`、`Os/tsort @main`、`O2/du @FUN_120e0`、`O2/who @FUN_9020` 做规整后逐行 IR diff：
- 4 个代表函数均**仅**移除序言 canary 的 6 条指令（`load @FS_OFFSET`、`getelementptr %notdec_stack.native, <slot>`、`add 40`、`inttoptr`、`load i64`、`store i64`）与模块级 `@FS_OFFSET` 全局声明；
- `O0/comm @FUN_303c` 与 `Os/tsort @main` 的全部局部动态数组索引、循环 PHI 与调用实参完好保留；
- `O2/du @FUN_120e0` 尾调用 `@fflush_unlocked` 与 `O2/who @FUN_9020` 尾调用 `@free` 均完好保留。

### 5.4 收尾结论

本次修改仅涉及 `NativeStackCanaryCleanup` 内部两处窄模式匹配修复，不涉及 `Arch2.md` 分析阶段增减，按 `workflow/Reviewer.md` 阶段 D 情况 1 执行 `rebase main` + 持 `worktrees/MERGE-LOCK` fast-forward 合流至 `main` 并释放 worktree。
