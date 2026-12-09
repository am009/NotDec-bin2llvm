# 20261209-09 Coreutils -Os dd/printf 大量 R8/R10/R11 store 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`-Os` 编译下 `dd` 与 `printf` 在单一函数中出现对称的 `R8=20 / R10=20 / R11=20`（共 120 条）`store` 终结的 `range_entry` 寄存器读
- **受影响范围**：`2` 个 case 共 `120` 条相关读：
  - `gcc13/Os/dd`：总 71 读中 `R8=20, R10=20, R11=20`（`store=63`）
  - `gcc13/Os/printf`：总 63 读中 `R8=20, R10=20, R11=20`（`store=63`）
- **建议分支名**：`fix/os-variadic-pad-r8-r10-r11`

## 1. 问题现象与关键指标

`gcc13/Os/printf` 的 `audit.txt`：
```text
Native register read audit: reads=63 entry=3 range_entry=60 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=1 store=63
  units: R10=20 R11=20 R8=20 RSP=1 ST0=1 ST1=1
  vararg consumers:
```

代表性残留读（`Os/dd`）：
- `FUN_6f88:%R8.clobber_read1533`、`FUN_6f88:%R10.clobber_read1539`、`FUN_6f88:%R11.clobber_read1545`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/dd/out.ll

# 1. 查看审计与追踪
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6f88:%R8.clobber_read1533'

# 2. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases dd,printf \
  --run-id repro-os-r8-r10-r11 --jobs 2 --start-stage stack-frame-rewrite
```


---

## 3. 根因分析（Reviewer 调研结论）

### 3.1 真实机器码语义与残留读来源

对照 `gcc13/Os/dd` 的 `FUN_6f88`（gnulib `vasnprintf`）与 `gcc13/Os/printf` 的 `FUN_3ddf`（同一 gnulib `vasnprintf`）反汇编、`000-stack-frame-rewrite-before.ll` 快照以及终态 `out.ll`，60+60=120 条 `R8`/`R10`/`R11` `store` 终结 `range_entry` 读的唯一根因如下：

1. **GCC `-Os` 的调用点 16 字节栈对齐补位 `push <dead_scratch_reg>`**：
   x86-64 SysV ABI 要求 `call` 时 `RSP ≡ 0 (mod 16)`。在 `vasnprintf` 向外部变参函数 `@__snprintf_chk` 传递奇数个 8 字节栈实参（或含 `long double` 的 24B/40B 栈实参区）时，GCC `-Os` 用 1–2 字节的 `push <死寄存器>` 替代 4 字节的 `sub $8, %rsp` 填充 outgoing 区最高地址处的 8 字节补位槽：
   - `dd` `bb_8ba8`（`printf` `bb_5a52`）：`push %r11`（`-8`，pad）→ `push %r9`（`&count`）→ `push %rax; push %rax; fstpt (%rsp)`（16B `long double`）→ `jmp bb_8c7b` → `call __snprintf_chk`（总 `-32`）→ `add $0x20, %rsp`。
   - `dd` `bb_8bb6`（`printf` `bb_5a60`）：`push %r10`（`-8`，pad）→ `push %r9`（`&count`）→ `sub $0x18, %rsp; fstpt 0x8(%rsp)` → `push %rax`（prec）→ `call __snprintf_chk`（总 `-48`）→ `add $0x30, %rsp`。
   - `dd` `bb_8c18`（`printf` `bb_5ac1`）：`push %r8`（`-8`，pad）→ `push %rax`（`&count`）→ `jmp bb_7db6` → `call __snprintf_chk`（总 `-16`）→ `bb_7dd4: pop %rdx; pop %rcx`（`bb_7dd6` 后两条分支 `bb_7de4`/`bb_8cbd` 均立刻全宽覆写 `@RCX`，`@RCX` 为死寄存器）。

2. **为何产生对称的 20/20/20 条 `clobber_read`**：
   - 在到达上述三条 `push` 的**所有 CFG 路径**上，`R8`/`R10`/`R11` 均在 10 处外部 libc 调用（`__errno_location`、6 处 `__snprintf_chk`、`malloc`、`realloc`、`__memcpy_chk`）处被 ABI clobber，之后从未被本函数局部写入（`visited_blocks = 36/36/47`，`writes = 0`，`hit_entry = false`，`internal_calls = 0`）。
   - `vasnprintf` 内含动态 `alloca`（`0x7f24: sub %rax, %rsp`），使后续循环内 `RSP` 相对 `entry_sp` 不可定，`store i64 %R11, ptr (inttoptr (%RSP - 8))` 留在非 native-frame 的 RAM `store` 上，在 `NativeRegisterDemandAnalysis` 中成为 `store` 初始观察根。
   - `R8`/`R10`/`R11` 的 64 位被观察位（经 range SSA 拆为 `[0:32]` 与 `[32:32]` 两段）沿循环 PHI 网反向传播至全部 10 个外部调用点，每点产出 2 条 `notdec.partial_read.i64.i32`，合计 `10 × 2 × 3 = 60` 条（`dd` 与 `printf` 各 60 条，共 120 条）。

3. **现有 `NativeStackPadSlot`（`lib/passes/stack/NativeStackPadSlot.cpp`）未能识别的两重原因**：
   - **动态 `alloca` 导致 `NativeStackAddressAnalysis::stackPointerBefore()` 返回 `nullopt`**：`collectSlotFacts()`（`NativeStackPadSlot.cpp:825-829`）依赖全局 `entry_sp` 坐标，丢失了动态 `alloca` 之后的块内 `push %REG`；
   - **callee 为外部变参函数 `@__snprintf_chk`**：`computeCalleeStackInfo()`（`NativeStackPadSlot.cpp:549-563`）仅对内部非变参函数计算固定栈参数字节数 `D`，且在 `vasnprintf` 中同一条 `call __snprintf_chk` 指令（如 `bb_7db6`、`bb_8c45`）在不同前驱边上甚至拥有不同的 `D`（16B 无 pad vs 8B + 8B pad），因此不能靠 callee 的固定 `D` 判定，而必须基于 **ABI 必然 clobber 的死寄存器值 + 调用点局部 outgoing 16 字节对齐布局 + 调用后栈回收验证**。

### 3.2 架构评估

- **不涉及 `Arch2.md` 分析阶段的增减**：`NativeStackPadSlot` 已是 `Arch2.md` §7.2 `stack-frame-rewrite` 内的 Phase 1（`NativeStackFrame.cpp:1151`）。
- **静态分析可严格 sound 证明（非猜测 `D`）**：在 x86-64 SysV 下，非返回 caller-saved 通用寄存器（`RDI`/`RSI`/`RCX`/`R8`/`R9`/`R10`/`R11`）在标准外部函数调用后按 ABI 必为未定义垃圾值；若其在所有到达路径上均由标准外部调用 clobber 且无任何写入，又位于 outgoing 调用区最外层 `[-8, 0)`（总 outgoing 深度 `-delta >= 16` 且为 16 的倍数）、调用前不读不写不逃逸、调用后立刻被 `add` 或死寄存器 `pop` 回收至 `delta == 0`，则将该 `push` 改写为纯 `RSP -= 8`（仅删 `store` 与死 `load @REG`/`inttoptr`，保留 `@RSP` 更新）语义完全等价。因此按 Reviewer 阶段 D 情况 1（纯修复）推进。

---

## 4. 精确修改规格与 Soundness 护栏

- **Worktree / 分支**：`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm4`（`fix/os-variadic-pad-r8-r10-r11`）
- **允许修改文件白名单（严格限定）**：
  - `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`
  - `lib/passes/stack/NativeStackPadSlot.cpp`
  - `tests/native_stack_pad_slot_test.cpp`
- **参考行号段**：
  - `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h:69-122`（`NativeStackPadSlotSummary`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:752-763`（`FunctionProcessor::run()`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:813-856`（`collectSlotFacts()`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1864-1925`（`applyPairFixpoint()` / `applyRewrites()`）
  - `lib/passes/stack/NativeStackPadSlot.cpp:1944-1961`（`FunctionProcessor` 成员）
  - `lib/passes/stack/NativeStackPadSlot.cpp:2063-2119`（`runNativeStackPadSlotPhase()` 与 `printNativeStackPadSlotSummary()`）
  - `tests/native_stack_pad_slot_test.cpp:1239-1267`（`main()` 入口与测试列表）

### 4.1 Summary 统计字段（`NativeStackPadSlot.h` & `NativeStackPadSlot.cpp`）

在 `NativeStackPadSlotSummary` 新增两项细分计数（不影响既有 `PadPushesFound` / `PadPushesRewritten` 单测语义）：
- `uint64_t ClobberedPadPushesFound = 0;`
- `uint64_t ClobberedPadPushesRewritten = 0;`

在 `printNativeStackPadSlotSummary` 打印 `clobbered_pad_pushes=`、`clobbered_pad_rewritten=`；在 `runNativeStackPadSlotPhase` 计算 `FunctionsWithPads` 时（`before`/`after`）将 `summary.ClobberedPadPushesRewritten` 一并计入。

### 4.2 新增 `identifyClobberedCallsitePads()` 判据与 6 条 Soundness 护栏（`NativeStackPadSlot.cpp`）

在 `FunctionProcessor::run()` 中于 `identifyProloguePad()` 之后、`applyPairFixpoint()` 之前调用 `identifyClobberedCallsitePads()`，收集验证通过的 `PendingClobberedPushes`（若某条 `StoreInst` 已在 `CallsitePadPushes` 或 `ProloguePadPush` 中则跳过，不重复计数与改写）。

仅当以下 **6 条护栏全部同时满足**时才判定为可消除的 call-clobbered 调用点补位 `push`：

1. **块内精确 8 字节寄存器 `push %REG` 形态（不依赖全局 `entry_sp`）**：
   - 在单个 `BasicBlock` 内用轻量局部 SP 偏移跟踪表（`DenseMap<Value *, int64_t>` + `currentDelta`）识别：
     - `load i64, ptr @RSP` 绑定到 `currentDelta`；
     - `add i64 %x, C` / `sub i64 %x, C` 线性传播偏移；
     - `store i64 %v, ptr @RSP` 更新 `currentDelta` 并记录本次 `spStepDelta`（若 `%v` 未跟踪则重置局部纪元，天然兼容之前的动态 `sub %rax, %rsp`）；
     - 8 字节非 volatile/非 atomic `StoreInst` 写入 `inttoptr(%addr)`，满足 `%addr` 偏移等于 `currentDelta`、且此前紧邻的 `@RSP` 写（中间无其它 `@RSP` 写或非 helper 调用）步长为 `-8`；
     - 被写值来自同块内非 volatile/非 atomic `LoadInst`：`%val = load i64, ptr @REG`，且该 `load` 与 `store` 之间无对 `@REG` 的写/部分写，且 `%val` 单用（仅用于该 `store`）。
2. **`@REG` 为 x86-64 SysV 非返回 caller-saved 通用寄存器**：
   - `regName` 必须属于 `{"RDI", "RSI", "RCX", "R8", "R9", "R10", "R11"}`；
   - 且 `CalleeSaved.count(regName) == 0`，且不在 `Abi.Outputs` 中，且不等于 `SPName`（显式排除 `RAX`/`RDX`/callee-saved/标志/段/浮点寄存器）。
3. **纯外部调用 clobber 溯源（有界反向 CFG，严防 `-fipa-ra` 误判与循环漏检）**：
   - 从 `load @REG` 的前一条指令起向后扫 `startBlock` 前缀；若未停止，将 `startBlock` 所有前驱压入 worklist，并**只对从 block 尾（terminator）起完整扫描的块记录 `visited`**（确保循环回边回到 `startBlock` 时会扫描 `load @REG` 之后的后缀，不错过循环尾部的写或调用）。
   - 有界上限：`MaxBlocks = 128`，`MaxInstructions = 32768`；超限一律保守拒绝。
   - 每条路径上：
     - 遇到对 `@REG` 的任何写（`StoreInst` 写 `@REG` 或 `notdec.partial_write.*` 写 `@REG`）→ **拒绝**；
     - 到达无前驱的入口块仍未遇到 clobber 屏障 → **拒绝**（可能是入口形参或 static chain）；
     - 遇到非 lifter-helper 的 `CallBase`：必须是**直接调用标准外部声明**（`callee != nullptr && callee->isDeclaration()`，且排除非标准 ABI stub：`__tls_get_addr`、`_dl_runtime_resolve*`、`__fentry__`、`mcount`、`_mcount`、`__cyg_profile_func_enter`、`__cyg_profile_func_exit`、`__morestack`），此时该路径停止并记录 `sawExternalClobber = true`。遇到内部函数调用或间接调用一律**拒绝**（避免误伤 GCC `-fipa-ra` 跨内部调用保留的寄存器值）。
   - 要求至少命中 1 次标准外部调用且无任何路径失败。
4. **前向 outgoing 调用点与 16 字节对齐布局验证（有界前向 CFG）**：
   - 从 candidate `padStore` 之后起，携带初始局部 `valDelta`（已平移至 `prePushDelta == 0`，因此 `padStore` 的地址与刚写完的 `@RSP` 为 `-8`）和 `currentDelta = -8` 前向遍历 CFG（`MaxForwardBlocks = 16`，`MaxForwardInsts = 512`；有环、超限或汇合块出现不同 `currentDelta` 一律**拒绝**）。
   - 到达每个真实 `CallBase`（`!isLifterHelper`）之前：
     - 任何未跟踪的 `@RSP` 写、或 `currentDelta >= 0`（未到调用就退栈）→ **拒绝**；
     - 任何重叠 `[-8, 0)` 的内存 `load` 或（除 `padStore` 本身外的）内存 `store` → **拒绝**（防止误删真实局部变量槽或 `fstpt` 覆写槽）；
     - 任何 `valDelta` 中偏移 `< 0`（outgoing 区内）的整数值不得逃逸：仅允许用于 `@RSP` 的 `store`、常量 `add`/`sub`、`icmp`/`lshr`/`trunc`/`and`（x86 标志位计算）、以及 `inttoptr`（且 `inttoptr` 结果仅允许作为 `load`/`store` 的指针操作数，不得被存为值、传参、GEP/cast 到未知用途或进入 `phi`/`select`/`ret`）。任何逃逸 → **拒绝**；
     - 不允许到达 `ReturnInst` / `UnreachableInst` / 无后继而未遇到真实调用。
   - 在每个到达的真实 `CallBase` 处：
     - 必须满足 `currentDelta <= -16 && ((-currentDelta) % 16 == 0)`（至少存在 8 字节更低地址的实参槽，且总 outgoing 区大小为 16 的正整数倍）；
     - 若该 `CallBase` 为内部函数且 `CalleeInfo` 为 `Known && !Variadic && !Escaped && !Incomplete`，额外校验 `info.Bytes == static_cast<uint64_t>(-currentDelta - 8)`，绝不与已知 `D` 矛盾。
5. **调用后栈回收验证（紧邻调用，还原 `delta == 0`）**：
   - 对每条已到达的真实 `CallBase`，从 `call->getNextNode()` 起以 `reclaimDelta = currentDelta` 前向扫描，允许穿过最多 2 跳无条件分支（如 `bb_7db6 -> bb_7dd4`），直到 `reclaimDelta == 0`：
     - 未回到 `0` 之前遇到另一真实 `CallBase`、条件分支、`ret`、未跟踪 `@RSP` 写、`reclaimDelta > 0` 或非 `pop` 形态对 `[-8, 0)` 的内存读 → **拒绝**；
     - 若遇到读取 `[-8, 0)` 的 `LoadInst`：必须是精确位于 `-8` 的 8 字节单用 `load`，其唯一使用者是同块中位于其后的 `store i64 %load, ptr @POP_REG`，其中 `@POP_REG` 是非 `CalleeSaved`、非 `RSP` 的寄存器全局，且通过有界前向死值检查 `isRegisterDeadAfter(*popRegStore, popRegName)`（`MaxDeadBlocks = 16`：从 `popRegStore->getNextNode()` 起在所有前向路径上，`@POP_REG` 在任何读 `load @POP_REG` / `notdec.partial_read(@POP_REG)`、内部/间接调用或 `ReturnInst` 之前，都被全宽 `store @POP_REG` 覆写或被标准外部调用 clobber）。记录该已验证的死回收 `LoadInst`。
6. **已知 SP 槽的全局读者校验与安全改写**：
   - 若 `Addresses.stackPointerBefore(*padStore)` 有值，则检查 `LoadsBySlot[slotKey(*sp)]`：除上述步骤 5 已验证的死回收 `LoadInst` 外，不得存在任何其它同槽 `LoadInst`（防止非 `pop` 或其它路径读到该槽）。
   - `applyRewrites()` 中对 `PendingClobberedPushes` 执行与 `PendingCallsitePushes` 完全相同的改写：仅删除 `padStore` 及其由此变死的 `value`（`load @REG`）与 `pointer`（`inttoptr`），**完整保留 `RSP -= 8` 的 `@RSP` 算术与写回**；并按 `NOTDEC_TRACE_PAD` 输出 `CLOBBER_PAD` 诊断。

### 4.3 新增单元测试规格（`tests/native_stack_pad_slot_test.cpp`）

补充 6 组针对性正/负例单测：
1. **正例 1（动态 `alloca` + 外部调用 + `add $32, %rsp` 回收）**：函数经非确定 `sub %rax, %rsp` 后调 `@ext_setup`（clobber `R11`），再 `push %r11`（pad）、`push %r9`、`push %rax; push %rax`、`call @__snprintf_chk`、`add $32, %rsp`（还原 `dd` `bb_8ba8` 形态）→ `ClobberedPadPushesFound == 1`、`ClobberedPadPushesRewritten == 1`，`@R11` 读消除，所有 `@RSP` 更新保留且 IR verify 通过。
2. **正例 2（跨块调用 + `pop %rdx; pop %rcx` 死寄存器回收，含双分支覆写 `@RCX`）**：`@ext_setup` 后 `push %r8`（pad）、`push %rax`、`br call_bb` → `call @__snprintf_chk` → `br reclaim_bb` → `pop %rdx; pop %rcx` → 条件分支两路均全宽覆写 `@RCX`（还原 `dd` `bb_8c18 -> bb_7db6 -> bb_7dd4 -> bb_7dd6` 形态）→ `ClobberedPadPushesRewritten == 1`，`@R8` 读消除。
3. **负例 1（寄存器在外部调用后被局部写入）**：`@ext_setup` 后写入 `@R8` 再 `push %r8` → 必须保留，`ClobberedPadPushesRewritten == 0`，`countLoadsOf(R8) == 1`。
4. **负例 2（仅经内部函数调用，`-fipa-ra` 保护）**：调内部函数 `@internal_helper` 后 `push %r10` → 必须保守拒绝，`ClobberedPadPushesRewritten == 0`。
5. **负例 3（ABI 返回寄存器 `RAX` / callee-saved `RBX`）**：`@ext_setup` 后 `push %rax` 或 `push %rbx` → 必须拒绝，`ClobberedPadPushesRewritten == 0`。
6. **负例 4（`pop %rcx` 后 `@RCX` 被读取，非死寄存器；以及循环回边后缀写入 `@R10`）**：
   - 4a：`pop %rcx` 后存在 `load @RCX` → 拒绝改写；
   - 4b：循环块内 `push %r10` 之后在块尾写入 `@R10` 并回跳到循环头 → 反向扫描必须发现循环回边上的写并拒绝改写。

---

## 5. 分级验收计划

1. **工单内轻量验收（`dsh` 执行）**：
   - `ninja -C build native_stack_pad_slot_test` 退出 0；
   - `./build/bin/native_stack_pad_slot_test` 退出 0；
   - 禁止 `dsh` 重链 `notdec-native-llvm`、跑全量 `ctest` 或执行 `git commit`。
2. **Reviewer 独立审计与里程碑验收**：
   - 审读完整 `git diff`，复跑 `native_stack_pad_slot_test`；
   - 在 `$WT` 增量编译 `notdec-native-llvm`，运行日志复现命令（`gcc13/Os` `dd,printf` `--start-stage stack-frame-rewrite`），核对 `R8`/`R10`/`R11` 读清零（`dd` `71→11`、`printf` `63→3`）、LLVM 22 `llvm-as` + `opt -passes=verify` 通过；
   - 抽检 `dd` `FUN_6f88` 与 `printf` `FUN_3ddf` 终态 IR 语义，确认真实参数（`&count`、`long double`、`prec`、`val`）和 `RSP` 算术完全保留无损；
   - 补跑 `fortune` x86_64/i386 与 coreutils `gcc13/Os` 抽样回归确认无回退。


---

## 6. 执行、审计与验收记录

### 6.1 工单委派与两轮审计闭环

- **Worktree / 分支**：`worktrees/NotDec-bin2llvm4`（`fix/os-variadic-pad-r8-r10-r11`，基于 `main` `a33edc0`）。
- **工单 1（`dsh` 会话 `session-fb99acf5-1b9f-46c9-b0f6-26912ba37567`，`exit=0`，`completed`）**：
  - 按第 4 节规格在 `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h` 新增 `ClobberedPadPushesFound` / `ClobberedPadPushesRewritten`；
  - 在 `lib/passes/stack/NativeStackPadSlot.cpp` 实现 `identifyClobberedCallsitePads()` 及 6 条 soundness 护栏与改写逻辑；
  - 在 `tests/native_stack_pad_slot_test.cpp` 补齐 7 个正/负例单测。
- **Reviewer 二次代码审计与实测纠偏（发现 3 处收口项）**：
  1. `isRegisterDeadAfter()` 对后续外部调用直接以 `isStandardExternalClobber` 判定死值，未排除未知外部或变参调用可能读取 `RDI`/`RSI`/`RDX`/`RCX`/`R8`/`R9`/`RAX` 实参的情况；
  2. `Os/printf` 的 `FUN_3ddf` `bb_5ac1`（`push %r8`）调用后 `bb_4c3c: pop %rdx; pop %rcx` 的错误清理分支经 `free`（`FixedArgs=1`）、`abort`/`__stack_chk_fail`（`FixedArgs=0`）与 23 个块后直达 `common.ret`，需接入 `defaultNativeExternalPrototypes()` 精确判定“不读目标寄存器且 clobber”、允许非返回 caller-saved 寄存器在 `ret` 处判死，并将 `MaxDeadBlocks` 扩至 `64`（加 `MaxDeadInsts=4096`）；
  3. 收紧 `outgoingUseAllowed()`（`Sub` 仅允许 `operandIndex==0`、`LShr` 常量移位 `>=56`、`And` 常量掩码 `<=0xff`、`Trunc` 目标位宽 `<=8`）并在 `maybeIdentifyClobberedPush()` 校验补位槽自身 `IntToPtrInst` 无逃逸。
- **工单 2（`dsh` 会话 `session-cc2cbe9a-490f-4439-8a05-29c296cfb9a2`，`exit=0`，`completed`）**：
  - 完整落实上述 3 项修正（新增 `externalCallClobbersWithoutReading()`），并追加 3 组对应单测（`testClobberedPadPopDeadViaKnownExternAndRet`、`testClobberedPadPopLiveIntoUnknownExternKept`、`testClobberedPadOutgoingAndEscapeKept`）。

### 6.2 单元测试与回归验证

- **单元测试（全绿，退出码 0）**：
  - `native_stack_pad_slot_test`（含新增 10 组 clobbered pad 正/负例）— `passed`
  - `native_register_stack_test` — `passed`
  - `native_register_demand_test` — `passed`
  - `native_register_interface_test` — `passed`
- **`fortune` 双架构回归**：
  - `fortune x86_64`：`reads=0`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过；
  - `fortune i386`：`reads=11`（与基线一致，无回退），LLVM 22 `llvm-as` + `opt -passes=verify` 通过。

### 6.3 复现命令指标对比与真实 IR 语义抽检

复现运行目录：`/sn640/NotDec-bin2llvm-Bench/runs/repro-os-r8-r10-r11-fix`（`--compiler gcc13 --opts Os --cases dd,printf --start-stage stack-frame-rewrite`）：

| Case | 基线 (`b1dc360`) reads | 修复后 reads | `R8` / `R10` / `R11` | `range_entry` | `unknown` / `poison` | LLVM 22 verify |
|---|---:|---:|---|---:|---:|---|
| `gcc13/Os/dd` | 71 (`R8=20, R10=20, R11=20, RCX=10, RSP=1`) | **3** (`RCX=2, RSP=1`) | **0 / 0 / 0** | 68 → **0** | 0 / 0 | **OK** |
| `gcc13/Os/printf` | 63 (`R8=20, R10=20, R11=20, RSP=1, ST0=1, ST1=1`) | **3** (`RSP=1, ST0=1, ST1=1`) | **0 / 0 / 0** | 60 → **0** | 0 / 0 | **OK** |

补充抽样回归（`/sn640/NotDec-bin2llvm-Bench/runs/repro-os-r8-r10-r11-smoke-os`，全部 14 个 `gcc13/Os` case）：`14/14 ok`、`14/14 verify_ok=true`、`unknown=0`、`poison=0`，总残留读 `255 → 57`（0 个 case 上升）。

**真实 IR 语义抽检结论**：
- `Os/dd` `FUN_6f88`（`bb_8ba8`、`bb_8bb6`、`bb_8c18`）与 `Os/printf` `FUN_3ddf`（`bb_5a52`、`bb_5a60`、`bb_5ac1`）中，3 处补位 `push` 的垃圾 `store` 与 60 条 `clobber_read` 全部消除，函数内已无任何 `@R8`/`@R10`/`@R11` 引用；
- 所有真实栈实参写（`&count` 在 `-16`、`long double` `i80` 在 `-32`、`prec` 在 `-48`、`__snprintf_chk` 全部 6 个 GP 实参）及全部 `@RSP` 栈指针偏移算术（`-16`/`-32`/`-48` 与调用后 `+16`/`+32`/`+48`）完整保留；
- 额外命中的 `Os/dd` `FUN_693f` `bb_6c38` 经反汇编核实为 `0x6c70: call dcgettext; 0x6c78: push %r8; jmp 6cc5 -> push %r13 -> call __fprintf_chk`，确为真实 `-Os` 调用点对齐补位 `push`。
