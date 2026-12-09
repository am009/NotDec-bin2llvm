# 20261209-06 Coreutils FS_OFFSET.entry.gap_read 残留寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`FS_OFFSET` 寄存器的 `entry.gap_read`（终结 sink 为 `address`）在多个优化等级残留
- **受影响范围**：`6` 个 case 共 `7` 条 `FS_OFFSET` 读：
  - `gcc13/O0/wc`（仅剩 1 条 `FS_OFFSET` 读，清零即可达到 0 读）
  - `gcc13/O2/wc`、`gcc13/O3/wc`、`gcc13/Os/wc`（各 1 条 `FS_OFFSET`）
  - `gcc13/O0/printf`（2 条 `FS_OFFSET`）
  - `gcc13/O2/sort`（1 条 `FS_OFFSET`）
- **建议分支名**：`fix/fs-offset-entry-gap-reads`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O0/wc` 的 `audit.txt`：
```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1
  units: FS_OFFSET=1
  vararg consumers:
```

代表性残留读：
- `O0/wc`：`FUN_bc5e:%FS_OFFSET.entry.gap_read`（`load i64, ptr @FS_OFFSET`）
- `O0/printf`：`FUN_30e8:%FS_OFFSET.entry.gap_read`、`FUN_4625:%FS_OFFSET.entry.gap_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O0/wc/out.ll

# 1. 查看审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 FS_OFFSET 残留读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_bc5e:%FS_OFFSET.entry.gap_read'

# 3. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0,O2,O3,Os --cases wc \
  --run-id repro-fs-offset --jobs 4 --start-stage stack-frame-rewrite
```

---

## 3. Reviewer 根因分析

使用 `--register-read-audit`、`--register-read-trace`、原始 ELF 反汇编（`objdump -d`）以及各 case 的 stage 快照（`001-stack-frame-rewrite-after.bc` / `002-local-register-ssa-after.bc` / `003-register-interface-rewrite-after.bc`）逐一核查全部 6 个 case、7 条 `FS_OFFSET.entry.gap_read` 残留寄存器读。

7 条读全部源自 `add i64 %FS_OFFSET.entry.gap_read, 40`（即 x86-64 glibc 栈保护 canary 槽 `fs:0x28`），属于 `NativeStackCanaryCleanup`（`lib/passes/stack/NativeStackCanaryCleanup.cpp`）的三处独立匹配盲区，**不涉及 `Arch2.md` 分析阶段的增减**（属纯 Bug 修复）：

### 根因 A（4 个 case / 4 条读）：`gcc13/{O0,O2,O3,Os}/wc`（`FUN_bc5e` / `FUN_8dd0` / `FUN_9510` / `FUN_7b5f`）

- **二进制与 IR 形态**：函数序言为了 32 字节 AVX2 对齐执行动态栈对齐（`and $-32, %rsp`）和大栈帧探测循环（`sub $0x1000, %rsp; orq $0, (%rsp)`），导致 `NativeStackFrameRewrite` 无法把 canary 保存槽本地化到 `notdec_stack.native` alloca；序言保存与尾声检查分别通过独立的 `load i64, ptr @RSP` + 相同正偏移（如 `+17368` / `+16440` / `+16376`）寻址：
  - 序言：`%RSP78 = load i64, ptr @RSP` → `add %RSP78, +17368` → `inttoptr` → `store i64 %canary`
  - 尾声：`%RSP1424 = load i64, ptr @RSP` → `add %RSP1424, +17368` → `inttoptr` → `load i64` → `sub %saved, fs:0x28` → `je` / `call __stack_chk_fail`
  - 两者之间在所有路径上均无任何 `@RSP` 写入。
- **源码定位**：
  - `loadIsSavedCanarySlot`（`NativeStackCanaryCleanup.cpp:626-633`）已通过 `stackPointerSavedCanaryPointer` 接受 `@RSP + nonzero` 槽位，因此 `eraseStackCanaryPredecessor` 成功移除了尾声检查与 `__stack_chk_fail`；
  - 但 `findSavedCanaryStore`（`NativeStackCanaryCleanup.cpp:1340-1389`）在 `samePointerValue` 失败后，跨 `load` 配对回退分支（`:1350-1378`）仅调用了 `framePointerRegisterOffset`（`:499-564`，仅识别 `RBP`/`EBP`/`BP`），**未支持栈指针寄存器 `stackPointerRegister`（`RSP`/`ESP`）**，导致未能配对删除序言 canary `store`；
  - 后续 `eraseOrphanPrologueCanaryStores` 仅处理 `notdec_stack.native` alloca 槽，无法接手 `@RSP` 相对寻址，于是序言 `load fs:0x28` 与 `%FS_OFFSET.entry.gap_read` 残留至终态 IR。

### 根因 B（1 个 case / 2 条读）：`gcc13/O0/printf`（`FUN_30e8` / `FUN_4625`）

- **二进制与 IR 形态**：两函数均返回 `long double`（`x86_fp80`，置于 x87 栈顶 `ST0`）。GCC `reg-stack` 在尾声先 `fldt` 加载返回值，再做 `sub %fs:0x28, %rax; je ...`，在 mismatch 分支调用 `__stack_chk_fail` 之前插入 `fstp %st(0)` 清栈：
  ```asm
  3264: dd d8            fstp %st(0)
  3266: e8 65 f2 ff ff   call __stack_chk_fail@plt
  ```
  - 早期清理（`001-stack-frame-rewrite-after.bc`）时 fail 块 IR 为：
    ```llvm
    bb_3264:
      %ST1_val = load i80, ptr @ST1, align 4
      store i80 %ST1_val, ptr @ST0, align 4, !notdec.register.access !...
      %162 = call x86_fp80 @notdec.x87.pop()
      store x86_fp80 %162, ptr @ST1, align 4
      call void @__stack_chk_fail()
      br label %common.ret
    ```
  - 晚期清理（`003-register-interface-rewrite-after.bc`）时 fail 块 IR 仍残余 `%23 = call x86_fp80 @notdec.x87.pop(); call void @__stack_chk_fail(); unreachable`。
- **源码定位**：`blockOnlyCallsStackCheckFail`（`NativeStackCanaryCleanup.cpp:1039-1088`）与 `storeIsFailCallSetup`（`:993-1001`）仅放行 `notdec_native_*` / `notdec.register.summary_*` 调用和局部 alloca / 常量值 setup `store`，拒绝了 `notdec.x87.pop()` 调用以及写往 `@ST0`/`@ST1` 的 x87 窗口移位 `store`，导致整条 canary 检查边和序言保存都未被识别移除。

### 根因 C（1 个 case / 1 条读）：`gcc13/O2/sort`（`FUN_10450`）

- **二进制与 IR 形态**：
  1. 尾声成功块 `bb_107bd` 以尾调用 `tail call void @free()` 结束；早期清理虽移除了 `__stack_chk_fail` 检查，但 `registerStoreIsDeadAfterCheck`（`:1467-1543`）保守地认为 `@free()` 可能读 `@RAX`，未删尾声 `store @RAX`，使 `savedLoad` 暂时仍有使用者而跳过序言保存删除。
  2. 经 `local-register-ssa` 与 `register-interface-rewrite` 后，`@free` 仅消费 `RDI`，尾声 `load` 与 `sub` 完全死去并被清理，序言保存 `store i64 %unique_6b00_843, ptr %notdec_stack.native.ptr2555`（偏移 `280`，大小 `8`，区间 `[280, 288)`）成为彻底无读者的孤儿 canary 保存。
  3. 晚期 `eraseOrphanPrologueCanaryStores` 调用 `orphanCanaryStoreIsSafe`（`NativeStackCanaryCleanup.cpp:2213-2305`）时，函数中存在一条由 InstCombine 生成的指针 PHI 读取：
     ```llvm
     %storemerge.in = phi ptr [ %notdec_stack.native.ptr2561, %bb_107e0 ], [ @R10, %bb_11084 ]
     %storemerge = load i64, ptr %storemerge.in, align 1
     ```
     其中 `%notdec_stack.native.ptr2561` 为 `notdec_stack.native + 224`（`[224, 232)`，与 `[280, 288)` 完全不相交），`@R10` 为寄存器全局（与帧无关）。
- **源码定位**：`orphanCanaryStoreIsSafe` 的 `LoadInst` 检查分支（`:2242-2268`）先调用 `nativeFrameConstantOffset`（不支持 `PHINode` / `SelectInst`，返回 `nullopt`），随即退化到 `pointerDerivesFromAlloca`（`:2166-2211`），后者只要任意一条 PHI 入边源自 `%notdec_stack.native` 即返回 `true`，误判该不重叠读可能读取 canary 槽，从而阻断了孤儿序言保存清理。

---

## 4. 修复规划与 Soundness 护栏

### 4.1 允许修改的文件白名单

- `lib/passes/stack/NativeStackCanaryCleanup.cpp`（精确修改区间：`:499-565`、`:993-1088`、`:1340-1402`、`:1715-1720`、`:1865-1880`、`:2213-2270`）
- `tests/native_register_stack_test.cpp`（在末尾新增正/负例单元测试并在 `main()` 注册）

### 4.2 具体改动规格

1. **修复 A（跨 `load @RSP/@ESP` 配对序言保存槽）**：
   - 将 `isFramePointerRegister` / `framePointerRegisterOffsetFromInteger` / `framePointerRegisterOffset`（`:499-564`）泛化为支持 `RBP`/`EBP`/`BP` **或**当前 ABI 栈指针寄存器 `stackPointerRegister`（非空且 `registerName(global) == stackPointerRegister`）。
   - 为 `findSavedCanaryStore`（`:1340`）与 `eraseSavedCanaryStore`（`:1391`）增加 `llvm::StringRef stackPointerRegister` 参数，并由 `eraseStackCanaryPredecessor`（`:1718`、`:1869`）透传。
   - **Soundness 护栏**：
     - 保持原有全部约束：`savedLoad` 已通过 `loadIsSavedCanarySlot` 校验（对栈指针要求 `offset != 0`）；`store` 与 `savedLoad` 必须为完全相同的 `(GlobalVariable*, offset)`；`dominators.dominates(store, &savedLoad)` 必须成立；`registerUnmodifiedBetween(*store, savedLoad, *savedFrame->first)` 必须成立（任意路径上有任意 `@RSP`/`@ESP` 写或 `partial_write`，或超过 512 块上限，均保守拒绝）；`store` 的值必须通过 `findTlsCanaryAddress` 验证且为函数内唯一匹配；仅当 `savedLoad` 在检查移除后真正 `use_empty()` 时才删序言保存。

2. **修复 B（识别 fail 块中编译器插入的 x87 `fstp %st(0)` 清栈）**：
   - 新增辅助函数 `isX87DiscardSetupCall(llvm::CallInst &call, llvm::BasicBlock &block)`：仅放行声明为 `notdec.x87.pop`、0 参数，且所有使用者（若有）均位于同一 `block` 内的调用。
   - 在 `blockOnlyCallsStackCheckFail`（`:1048-1062`）的 `!sawFailCall` 分支中放行 `isX87DiscardSetupCall(*call, block)`。
   - 在 `storeIsFailCallSetup`（`:993-1001`）中，在非 volatile/非 atomic 前提下，额外放行写往 x87 窗口寄存器 `@ST0` 或 `@ST1` 的 `store`（`storeWritesRegister(store, "ST0") || storeWritesRegister(store, "ST1")`）。
   - **Soundness 护栏**：
     - 严格遵循 `docs/MatchingCompiler.md` 固定模式匹配原则，**不放行**任意普通内存 `store`、普通寄存器 `store` 或其他 `notdec.x87.*` / 外部函数调用；fail 块仍必须无条件命中 `failCall != nullptr`。

3. **修复 C（`orphanCanaryStoreIsSafe` 对 `LoadInst` 指针支持 `PHINode` / `SelectInst` 逐分支精确偏移重叠检查）**：
   - 新增辅助函数 `pointerMayOverlapFrameSlot(llvm::Value *value, llvm::AllocaInst &frame, int64_t slotOffset, uint64_t slotSize, uint64_t accessSize, const llvm::DataLayout &layout, llvm::SmallPtrSetImpl<llvm::Value *> &visited)`：
     - `stripPointerCasts()` 后若已访问则返回 `false`（破 PHI 环并保证线性复杂度）；
     - 若 `nativeFrameConstantOffset(value, layout)` 成功：仅当 `slot->first == &frame` 且区间 `[slot->second, slot->second + accessSize)` 与 `[slotOffset, slotOffset + slotSize)` 重叠时返回 `true`，否则返回 `false`；
     - 若为 `PHINode`：空入边保守返回 `true`，否则任一 incoming 递归返回 `true` 则返回 `true`，全不相交则返回 `false`；
     - 若为 `SelectInst`：true/false 分支任一返回 `true` 则返回 `true`；
     - 其余情况（含动态 GEP、`gep(%phi, off)`、`inttoptr` 等）一律退回保守的 `pointerDerivesFromAlloca(value, &frame, seen)`。
   - 在 `orphanCanaryStoreIsSafe`（`:2242-2268`）的 `LoadInst` 检查中调用 `pointerMayOverlapFrameSlot`。
   - **Soundness 护栏**：不放宽 `pointerEscapesSlot`（逃逸检查保持原状）；对循环自增 PHI 指针（如 `phi [ gep(frame, 224), gep(phi, idx) ]`）或任一入边重叠 canary 槽的 PHI/Select，均必须保守返回 `true` 保留 canary 保存。

### 4.3 单元测试规格（`tests/native_register_stack_test.cpp`）

新增 3 组测试函数（涵盖正例与负例）并在 `main()` 注册：
1. `testStackCanarySavedStoreMatchesAcrossStackPointerLoads()`：
   - 正例：序言与尾声分别通过不同 `load @RSP` + 相同正偏移（如 `+17368`）读写 canary，中间无 `@RSP` 写入（允许中间有普通函数调用）→ 检查与序言保存、`FS_OFFSET` load 全部清除。
   - 负例：两者之间任意路径修改 `@RSP`（`store ..., ptr @RSP`）→ 尾声检查清除但序言保存与 `FS_OFFSET` load 保守保留。
2. `testStackCanaryFailBlockWithX87PopIsRemoved()`：
   - 正例 1（早期形态）：fail 块含 `load @ST1` → `store @ST0` → `call @notdec.x87.pop()` → `store @ST1` → `call @__stack_chk_fail()` → 检查、fail 块、序言保存与 `FS_OFFSET` load 全部清除。
   - 正例 2（晚期形态）：fail 块含 `call @notdec.x87.pop()` → `call @__stack_chk_fail(); unreachable` → 全部清除。
   - 负例：fail 块在 `call @__stack_chk_fail()` 前含额外 RAM 全局 `store` 或普通副作用调用 → 整条 canary 检查与 fail 块必须保留。
3. `testPhiLoadOfNonOverlappingFrameSlotAllowsOrphanCanaryCleanup()`：
   - 正例：孤儿 canary 保存在 `frame + 280`（8 字节），活跃 `load i64` 指针为 `phi ptr [ gep(frame, 224), %b1 ], [ @other_global, %b2 ]` → 孤儿保存与 `FS_OFFSET` load 被清除。
   - 负例 1：PHI 其中一条入边为 `gep(frame, 276)`（`[276, 284)` 与 `[280, 288)` 重叠）→ 孤儿保存与 `FS_OFFSET` load 必须保留。
   - 负例 2：PHI 回边为 `gep i8, ptr %phi, i64 %idx`（循环动态偏移源自 `frame`）→ 孤儿保存与 `FS_OFFSET` load 必须保留。

### 4.4 工单拆解与轻量分级验收

- **工单 T1**（单工单聚焦 `NativeStackCanaryCleanup.cpp` + `native_register_stack_test.cpp`）：
  - 在独立 worktree `$WT` 中实现修复 A/B/C 与上述 3 组单元测试；
  - 仅配置并增量编译运行 `native_register_stack_test`（秒级验收，不在 `dsh` 内编跑全量 `ctest` 或重链 `notdec-native-llvm`）；
  - Reviewer 审完 `git diff` 后，由 Reviewer 在 `$WT` 编出 `notdec-native-llvm` 并独立复跑全部 6 个代表性 coreutils case（`gcc13/{O0,O2,O3,Os}/wc`、`gcc13/O0/printf`、`gcc13/O2/sort`），核验 LLVM 22 verify、`--register-read-audit`（确认 7 条 `FS_OFFSET` 读全部清零且无其他指标回归）及真实 IR 语义抽检。

---

## 5. 实施与验收记录

### 5.1 工单执行与代码审计

- **Worktree / 分支**：`worktrees/NotDec-bin2llvm4`，分支 `fix/fs-offset-entry-gap-reads`
- **`dsh` 工单 T1**：退出码 `0`，`final.reason.kind == "completed"`（日志 `/tmp/dsh-fix-fs-offset-t1.jsonl`）。
- **白名单与 diff 审计**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`：
    1. 泛化 `isFramePointerRegister` / `framePointerRegisterOffsetFromInteger` / `framePointerRegisterOffset` 支持当前 ABI 的 `stackPointerRegister`（`RSP`/`ESP`），并由 `eraseStackCanaryPredecessor` 透传至 `findSavedCanaryStore` / `eraseSavedCanaryStore`；保留全部支配、同偏移、路径无写、唯一匹配与 `use_empty()` 护栏。
    2. 新增 `isX87DiscardSetupCall`（仅接受声明为 `notdec.x87.pop`、0 参且所有使用者均在同 fail 块内的调用），并在 `storeIsFailCallSetup` 放行写往 `@ST0`/`@ST1` 的非 volatile/atomic `store`。
    3. 新增 `pointerMayOverlapFrameSlot`（含 `visited` 破环与线性遍历），在 `orphanCanaryStoreIsSafe` 的活跃 `LoadInst` 路径对 `PHINode`/`SelectInst` 逐分支检查精确帧偏移重叠，动态指针/无法定偏移时回退 `pointerDerivesFromAlloca`。
  - `tests/native_register_stack_test.cpp`：新增并注册 3 组正/负例单元测试：`testStackCanarySavedStoreMatchesAcrossStackPointerLoads`、`testStackCanaryFailBlockWithX87PopIsRemoved`、`testPhiLoadOfNonOverlappingFrameSlotAllowsOrphanCanaryCleanup`。

### 5.2 单元测试与 Bench 复现验收

1. **单元测试**：
   - `ninja -C build native_register_stack_test`：退出码 `0`
   - `./build/bin/native_register_stack_test`：退出码 `0`
2. **全部 6 个受影响 Coreutils case 增量复现对比**（从 `000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`，全部经 LLVM 22 `llvm-as` 与 `opt -passes=verify` 退出码 `0`）：

| Case | 基线 reads（`FS_OFFSET`） | 修复后 reads（`FS_OFFSET`） | 指令数变化 | 全局数变化 | LLVM 22 verify |
|---|---:|---:|---:|---:|---|
| `gcc13/O0/wc` | 1 (`FS_OFFSET=1`) | **0 (`FS_OFFSET=0`)** | 7111 → 7104 (-7) | 4 → 3 (-1) | OK |
| `gcc13/O2/wc` | 2 (`FS_OFFSET=1`, `RSP=1`) | **1 (`FS_OFFSET=0`, `RSP=1`)** | 8134 → 8127 (-7) | 3 → 2 (-1) | OK |
| `gcc13/O3/wc` | 2 (`FS_OFFSET=1`, `RSP=1`) | **1 (`FS_OFFSET=0`, `RSP=1`)** | 9757 → 9750 (-7) | 9 → 8 (-1) | OK |
| `gcc13/Os/wc` | 4 (`FS_OFFSET=1`, `RSI=1`, `RSP=2`) | **3 (`FS_OFFSET=0`, `RSI=1`, `RSP=2`)** | 6329 → 6322 (-7) | 6 → 5 (-1) | OK |
| `gcc13/O0/printf` | 3 (`FS_OFFSET=2`, `ST1=1`) | **1 (`FS_OFFSET=0`, `ST1=1`)** | 11751 → 11716 (-35) | 2 → 1 (-1) | OK |
| `gcc13/O2/sort` | 56 (`FS_OFFSET=1`, ...) | **55 (`FS_OFFSET=0`, ...)** | 23485 → 23479 (-6) | 11 → 10 (-1) | OK |

- 全部 6 个 case 的 `FS_OFFSET` 残留读从 **7 条清零至 0 条**，`gcc13/O0/wc` 达到 **0 寄存器读**，且无新增 `unknown` / 寄存器写 / 其他寄存器读回归。
3. **`fortune` 双架构回归抽检**：
   - `fortune-x86_64`：`reads=0`，LLVM 22 verify OK；
   - `fortune-i386`：`reads=11`（0 条 `FS_OFFSET`/`GS_OFFSET`），LLVM 22 verify OK。

### 5.3 真实 IR 语义抽检

- `gcc13/O0/wc @FUN_bc5e`：diff 仅删去序言 `load @FS_OFFSET` → `add 40` → `inttoptr` → `load` → `add %RSP, 16376` → `inttoptr` → `store` 共 7 条 canary 指令及 `@FS_OFFSET` 全局，动态对齐/栈探测循环、AVX2 统计循环与返回值完全保留。
- `gcc13/O0/printf @FUN_30e8` / `@FUN_4625`：两函数的序言 canary 保存、尾声 canary 比较、含 `notdec.x87.pop` 的 `__stack_chk_fail` fail 块以及模块内 `@__stack_chk_fail` 声明与 `@FS_OFFSET` 全局均已完整移除；正常返回路径仍通过 `call void @notdec.x87.push(x86_fp80 ...); ret void` 忠实返回 `long double` 结果。
- `gcc13/O2/sort @FUN_10450`：仅删去偏移 `280` 的孤儿 canary 保存、`FS_OFFSET + 40` 加载链及 `@FS_OFFSET` 全局（-6 条指令），`%storemerge.in = phi ptr [ %notdec_stack.native.ptr17, %bb_107e0 ], [ @R10, %bb_11084 ]` 活跃读、`FUN_ff80` 传址调用及尾调用 `free` 均完好保留。

### 5.4 收尾结论

本次修改仅涉及 `NativeStackCanaryCleanup` 内部三处窄模式匹配修复，不涉及 `Arch2.md` 分析阶段增减，按 `workflow/Reviewer.md` 阶段 D 情况 1 执行 `rebase main` + 持 `worktrees/MERGE-LOCK` fast-forward 合流至 `main` 并释放 worktree。
