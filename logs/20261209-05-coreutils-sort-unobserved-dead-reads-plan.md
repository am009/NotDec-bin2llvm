# 20261209-05 Coreutils sort (O2/O3/Os) 与 tail (Os) 大量 unobserved (dead) 寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：大量被 `--register-read-audit` 归类为 `unobserved (dead)` 的残留寄存器读（`.clobber_read`，主要寄存器为 `RCX`、`R8`、`R9`、`R10`）
- **受影响范围**：共 **142 条** `unobserved (dead)` 读，集中在 4 个 case：
  - `gcc13/O2/sort`：总 56 读中 `unobserved=49 (dead=49)`（`FUN_a920 x38`, `FUN_e460 x4`, `FUN_eac0 x4`, `FUN_12680 x3`）
  - `gcc13/O3/sort`：总 52 读中 `unobserved=48 (dead=48)`（`FUN_129e0 x38`, `FUN_12f50 x4`, `FUN_12ca0 x3`, `FUN_148f0 x3`）
  - `gcc13/Os/sort`：总 50 读中 `unobserved=43 (dead=43)`（`FUN_95a2 x32`, `FUN_c1c5 x4`, `FUN_c68e x4`, `FUN_e9f7 x3`）
  - `gcc13/Os/tail`：总 7 读中 `unobserved=2 (dead=2)`（`FUN_5c35 x1`, `FUN_99df x1`）
- **建议分支名**：`fix/sort-unobserved-dead-reads`

## 1. 问题现象与关键指标

`gcc13/O2/sort` 的 `audit.txt`：
```text
Native register read audit: reads=56 entry=30 range_entry=26 post_call=0 placeholders=0 unobserved=49 (dead=49 cycle=0)
  sinks: address=2 control=3 external=2 store=6
  units: FS_OFFSET=1 R8=12 R9=13 RCX=24 RSP=2 ST0=1 ST1=1 ZMM0=2
  vararg consumers:
  unobserved FUN_12680 x3 e.g. RCX[0:64]
  unobserved FUN_a920 x38 e.g. R9[0:64]
  unobserved FUN_e460 x4 e.g. RCX[0:32]
  unobserved FUN_eac0 x4 e.g. RCX[0:64]
```

代表性残留读（`O2/sort` 与 `O3/sort`）：
- `O2/sort`：`FUN_a920:%R9.clobber_read`、`FUN_eac0:%RCX.clobber_read257`、`FUN_eac0:%R8.clobber_read260`
- `O3/sort`：`FUN_129e0:%R8.clobber_read`、`FUN_129e0:%R9.clobber_read`、`FUN_129e0:%RCX.clobber_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/sort/out.ll

# 1. 查看终结 sink / unobserved 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性 unobserved 读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_a920:%R9.clobber_read'
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_eac0:%RCX.clobber_read257'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,O3,Os --cases sort \
  --run-id repro-sort-unobserved --jobs 3 --start-stage local-register-ssa
```

---

## 3. Reviewer 根因分析（2026-12-09）

通过 `--register-read-audit`、`--register-read-trace`、stage 快照（`001-stack-frame-rewrite-after.bc` / `002-local-register-ssa-after.bc` / `003-register-interface-rewrite-after.bc`）、`NOTDEC_DEMAND_DUMP` 以及 `objdump` 反汇编核对，4 个受影响 case 的 142 条 `unobserved (dead)` 寄存器读归结为以下根因（均不涉及 `Arch2.md` 分析阶段的增减，属于纯 Bug 修复）：

### 3.1 `gcc13/Os/tail`（2 条 dead 读：`FUN_5c35 x1`、`FUN_99df x1`）

1. **二进制真实语义**：`objdump` 显示 `FUN_8474`（`close_fd`）入口有 GCC `-Os` 栈对齐惯用法 `push %r10`（`0x848a`），错误分支尾调用 `jmp error@plt` 前以 `pop %r9` 平衡栈（`0x84c8`）。`error(0, errno, _("closing %s"), ...)` 实际只使用 `RDI/RSI/RDX/RCX`（及 `R8`），不消费 `R9` 中的无意义对齐值 `%R10.entry`。
2. **Phase 1 -> Phase 2/3 行为错位**：
   - `002-local-register-ssa-after.bc` 中，`@error` 的 `!notdec.external_inputs` 为 `fixed=3 (RDI, RSI, RDX), vararg=1, maxargs=6`；`FUN_8474` 的 `error()` 调用点（callsite 5）生成了 `call_in(@R9, 0, %R10.entry, 5)`。
   - Phase 3（`NativeRegisterInterfaceRewrite.cpp:2799` `appendVarArgTails`）对外变参尾巴明确执行 `if (externalCallee && !valueIsLocalDefinition(info->Value)) continue;`，因此跳过并删除了 `call_in(@R9, %R10.entry)`，没有把 `%R10.entry` 传给 `error()`。
   - 然而 Phase 2（`NativeRegisterDemandAnalysis.cpp:1546` `initializeObservations()`）对所有 `!calleeHasFacts`（外部/未知/间接调用）无条件 `enqueue(boundary->Value, ...)`，既未检查外/间接调用的固定槽集合，也未对外变参尾巴检查 `isNativeLocalDefinitionValue`（等价于 `valueIsLocalDefinition`）。
   - 结果 `%R10.entry` 被误标为 `FUN_8474` 的 `EntryDemanded` 并成为 `FUN_8474(..., i64 %R10.arg)` 的死形参；调用者 `FUN_5c35` 被反向注入 `R10` 的 `LiveOut`（返回 `{ i64, i64 }`）并生成死读取 `load @R10`；`FUN_99df` 在 `call __errno_location()` 后也生成死读取 `%R10.clobber_read221 = load @R10` 喂给 `FUN_8474`。

### 3.2 `gcc13/{O2,O3,Os}/sort`（140 条 dead 读：`O2 x49`、`O3 x48`、`Os x43`）

`O2/sort` 的 `FUN_a920`、`O3/sort` 的 `FUN_129e0` 与 `Os/sort` 的 `FUN_95a2` 均为同一个 vararg 函数 gnulib `rpl_fcntl(int fd, int cmd, ...)`，所有 140 条 dead 读全部由该函数的接口与保存区误处理引起：

1. **Bug A — `NativeVarArgRewrite` 跨基本块误配 `va_list` 的 `gp_offset` 与 `fp_offset`**：
   - 三个优化等级的 `001-stack-frame-rewrite-after.bc` 中，`rpl_fcntl` 均有完整的 SysV vararg 序言（保存 `RDX/RCX/R8/R9` 到 `frame+64..88`，`test al, al` 守卫 `ZMM0..7` 保存，并在 `va_start` 块初始化 `gp_offset=16, fp_offset=48`）。
   - 但 `bb_aa00`（`F_DUPFD_CLOEXEC` 分支）中编译器对 `va_arg` 做了常量折叠并写出 `store i32 24, ptr [va_list+0]`。
   - `lib/passes/vararg/NativeVarArgRewrite.cpp:540-556` 在匹配 `fp.Value == 48` 与 `gp.Value == 8k` 时未校验 `gp.Store->getParent() == fp.Store->getParent()`（与同文件第 159–163 行、第 797 行 `VaListWindow` 的"同一基本块"定义不一致），将 `bb_aa00` 的 `gp=24` 与 `va_start` 块的 `fp=48` 错误配对，触发 `fixedGp != candidate` 并整函数放弃识别。
2. **Bug B — Phase 2 对内部 vararg 尾巴未对齐 Phase 3 过滤条件**：
   - `appendVarArgTails`（`NativeRegisterInterfaceRewrite.cpp:2805-2812`）对内部 vararg 调用点仅在满足 `abiInputIndex != ~0u` 且（`isNativeLocalDefinitionValue(val)` 或 `callerVarArg` 或 caller 自身已有该固定形参）时才将 `call_in` 接入 `...` 实参。
   - `NativeRegisterDemandAnalysis.cpp:1515-1549` 对 `internalVarArgTail` 无条件把 `boundary->Value` 放入初始观察值，导致调用者（如 `FUN_e460` 连续 4 次调用 `FUN_a920`）把前一次调用后的 `call_out(@RCX/@R8/@R9)` 或非 ABI 寄存器拉进 `LiveOut`，反过来把 `RCX/R8/R9` 锁进 callee 返回槽与大量死 `clobber_read`。
3. **Bug C — `eraseDeadNativeFrameSaves` 对"帧地址作为 store value 逃逸"的 soundness 漏洞**：
   - 在 `002-local-register-ssa-after.bc` 中，因 `rpl_fcntl` 未被识别为 vararg，`ptrtoint(frame+48)` 被 `store` 进 `va_list.reg_save_area`（`frame+32`）。Phase 2 `nativeFrameEscapes()`（`NativeRegisterDemandAnalysis.cpp:183-189`）正确将"帧派生值作为 `store` 的 value operand"判为逃逸，从而把 `RDX/RCX/R8/R9` 拉进 `FUN_a920` 形参。
   - 但 Phase 3 `eraseDeadNativeFrameSaves()`（`NativeRegisterInterfaceRewrite.cpp:589-603`）只检查了 `store->getPointerOperand()` 是否落在 `frame` 常量偏移，未检查帧派生值是否作为 `store->getValueOperand()` 存进内存；导致它误判 `escaped=false`，在 `003-register-interface-rewrite-after.bc` 直接删掉了 `store %RDX.arg / %RCX.arg / %R8.arg / %R9.arg`，既破坏了真实 vararg `RDX` 参数语义，又把本已进入返回槽的 `RCX/R8/R9` 变成全部 `unobserved (dead)`。

---

## 4. 修复规划与工单拆解

### 4.1 允许修改的文件白名单

- `lib/passes/vararg/NativeVarArgRewrite.cpp`（参考行号：`538-585`）
- `lib/passes/register/RegisterEliminationInternal.h`（参考行号：`685-785`）
- `lib/passes/register/RegisterSignatureSlots.cpp`（参考行号：`1105-1121`）
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考行号：`345-386`、`1480-1560`、`3545-3610`、`4045-4100`）
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（参考行号：`483-635`、`1062-1133`、`2796-2812`）
- `tests/native_register_vararg_test.cpp`（参考行号：`2205-2240`）
- `tests/native_register_demand_test.cpp`（参考行号：`2735-2774`）
- `tests/native_register_interface_test.cpp`（参考行号：`4525-4582`）

### 4.2 Soundness 护栏

1. `NativeVarArgRewrite.cpp` 仅限制 `gp_offset` 与 `fp_offset` 必须处于同一基本块（与 `VaListWindow` 定义一致）；**同一基本块内**若仍出现冲突的 `{8k, 48}` 对，必须继续保守返回 `std::nullopt`。
2. `NativeRegisterDemandAnalysis.cpp` 对外/间接/内部 vararg `CallIn` 的收窄必须严格与 `NativeRegisterInterfaceRewrite.cpp` 的真实消费条件保持一致：
   - 仅当调用点确有明确 shape（`IndirectCallInputs` 条目、已知原型、或 `!notdec.external_inputs` 非空静态形参/vararg shape）时才按 shape 过滤；缺失 metadata 时（如裸手写单测）保持原有保守行为。
   - 对非 vararg caller 透传给内部 vararg callee 尾巴的非本地定义值（`!isNativeLocalDefinitionValue`），不能一刀切永久丢弃：若 caller 自身在其他地方对该寄存器产生了 `EntryDemanded`（即 caller signature 将包含该固定槽），`addEntryDemanded` 在 bit 0 进入形参掩码时必须补唤醒这些延迟的 `CallIn`。
3. `eraseDeadNativeFrameSaves()` 必须与 `nativeFrameEscapes()` 保持一致：任何帧派生指针/整数作为 `store` 的 value operand 写入内存时，必须标记 `escaped = true` 与 `hasUnknownLoad = true`（并在能折出常量偏移时记入 `escapedPtrOffsets`），绝不能误删间接经栈槽加载的保存 store（如未重写 vararg 的 `RDX` 保存）。
4. 共享 `isNativeLocalDefinitionValue()` helper，避免在 `NativeRegisterDemandAnalysis.cpp` 与 `NativeRegisterInterfaceRewrite.cpp` 之间复制逻辑。

### 4.3 单元测试规格

- **T1（`tests/native_register_vararg_test.cpp`）**：
  - 正例：entry 块有 SysV vararg 序言及 `{gp_offset=16, fp_offset=48}` 初始化，且另一基本块有 `va_arg` 折叠后的 `store i32 24` 到同一 `gp_offset` 槽；验证 `runNativeVarArgRewrite` 成功识别并插入 `llvm.va_start`、`fixed_gp=2`。
  - 负例：同一基本块内出现两对冲突的 `(gp_offset, fp_offset=48)`，验证仍保守拒绝。
- **T2（`tests/native_register_demand_test.cpp` + `tests/native_register_interface_test.cpp`）**：
  - `native_register_demand_test` 正例 1：外部 vararg 调用点（`!notdec.external_inputs` `fixed=3, vararg=1`）第 6 槽 `call_in(@R9, %R10.entry)` 不得拉起 `R10` 的 `EntryDemanded`；
  - `native_register_demand_test` 正例 2：非 vararg caller 连续两次调用内部 vararg callee，第二次调用带着第一次调用的 `call_out(@RCX)` 落在 `call_in(@RCX)` 上，且 caller 自身不读 `RCX`，验证 `LiveOut(RCX)` 为 0；
  - `native_register_demand_test` 负例：外部 vararg 调用点的本地定义第 4 实参（如 `add` / 常量或局部 `load`），或 caller 自身已使用 `RCX` 为固定形参时的 `call_in(@RCX, %RCX.call_out)`，必须继续保持被观察；
  - `native_register_interface_test` soundness 正例：未触发 vararg 重写但把 `ptrtoint(frame + 48)` 存进 `frame + 32` 并经其加载读取的逃逸帧，`runNativeRegisterInterfaceRewrite` 不得删除 `frame + 64` 上的实参保存 `store`。

### 4.4 工单拆分（在独立 worktree `$WT` 中串行执行）

- **工单 T1**：修复 `NativeVarArgRewrite.cpp` 同块 `gp_offset`/`fp_offset` 匹配 + 补 `tests/native_register_vararg_test.cpp` 正/负例，增量编译运行 `native_register_vararg_test`。
- **工单 T2**：提取共享 `isNativeLocalDefinitionValue`、修复 `NativeRegisterDemandAnalysis.cpp` `CallIn` 观察条件与 `NativeRegisterInterfaceRewrite.cpp` `eraseDeadNativeFrameSaves` 逃逸判据 + 补 `tests/native_register_demand_test.cpp` 与 `tests/native_register_interface_test.cpp` 单测，增量编译运行 `native_register_demand_test` 与 `native_register_interface_test`。

- **工单 T3（增量复现 IR 语义抽检暴露的 2 处联动细节修复）**：
  1. `isNativeLocalDefinitionValue(value, slotGlobal)` 增加可选参数 `slotGlobal`：区分跨寄存器搬运前一次调用返回值（`call_out(@RAX)` 喂给 `call_in(@R8/@R9)`，如 `O2/sort` `FUN_9db0 -> FUN_f770`，属本地定义）与同寄存器 `CallOut` 残留（仍按透传处理）；
  2. `NativeRegisterInterfaceRewrite::functionReferencesGlobal` 过滤尚未在 `rewriteBodies()` 擦除的边界节点：`CallIn`/`CallOut`/`Exit` 不算 callee 入口对 `@REG` 的引用，`Entry` 仅当 `EntryObserved` 存在未被 `shape->Params` 覆盖的位（即 `buildEntryValue` 真会生成 `registerRead`）时返回 `true`，避免 `void ()` 内部 callee（如 `Os/sort` `FUN_7de7`、`Os/tail` `FUN_6461`）在调用点残留死 `partial_write(@RAX)`。

---

## 5. 实施与验收记录（2026-12-09）

### 5.1 改动汇总（均由 `dsh` 在独立 worktree `NotDec-bin2llvm2` 中完成）

| 文件 | 核心修改 |
|---|---|
| `lib/passes/vararg/NativeVarArgRewrite.cpp` | `analyzeFunction()` 配对 `gp_offset` 与 `fp_offset` 时要求 `gp.Store->getParent() == fp.Store->getParent()`，避免跨块常量折叠 `va_arg`（如 `bb_aa00` 的 `gp_offset=24`）干扰 `rpl_fcntl` 的 `va_start` 识别；同块冲突仍保守拒绝。 |
| `lib/passes/register/RegisterEliminationInternal.h`<br>`lib/passes/register/RegisterSignatureSlots.cpp` | 提取共享判据 `isNativeLocalDefinitionValue(llvm::Value *value, llvm::GlobalVariable *slotGlobal = nullptr)`，将跨寄存器 `CallOut` 搬运识别为本地定义，同时保持 `Entry` 与同寄存器 `CallOut` 为透传。 |
| `lib/passes/register/NativeRegisterDemandAnalysis.cpp` | 读取 `!notdec.external_inputs` 与 `!notdec.indirect_inputs`；在 `initializeObservations()` 中对齐 Phase 3 的外部/间接/内部 vararg `CallIn` 消费条件；新增 `DeferredInternalVarArgCallIns`，当 caller 某寄存器 bit 0 进入 `EntryDemanded` 时在 `addEntryDemanded()` 中补唤醒延迟的内部 vararg `CallIn`。 |
| `lib/passes/register/NativeRegisterInterfaceRewrite.cpp` | 1) `eraseDeadNativeFrameSaves()` 改为从 `frame` 按当前值遍历 `users()`，当帧派生值作为 `StoreInst::getValueOperand()` 写入内存时标记 `escaped = true; hasUnknownLoad = true`；<br>2) `inferShapeFromCallEvidence` 与 `appendVarArgTails` 改用共享 `isNativeLocalDefinitionValue(info->Value, info->Global)`；<br>3) `functionReferencesGlobal()` 增加 `entryBoundaryNeedsRegisterRead()`，忽略未擦除的 `CallIn`/`CallOut`/`Exit` 及 `EntryObserved` 已完全覆盖或为 0 的 `Entry` 边界。 |
| `tests/native_register_vararg_test.cpp` | 新增 `testVarArgPrologueAllowsFoldedGpAdvanceInSeparateBlock`、`testVarArgPrologueWithFoldedGpAdvanceInSameBlockIsRejected`。 |
| `tests/native_register_demand_test.cpp` | 新增 `testExternalVarArgUnwrittenSlotDoesNotPropagateEntryDemand`、`testInternalVarArgStaleCallOutDoesNotLeakIntoCaller`、`testInternalVarArgCrossRegisterCallOutMoveIsObserved`。 |
| `tests/native_register_interface_test.cpp` | 新增 `testEscapedFrameViaStoredPointerValueKeepsArgumentSaves`、`testVoidInternalCalleeDropsUnusedBoundaryCallInBeforeBodyRewrite`（rebase 到含 `35ebbaf` 的 `main` 时保留两侧全部测试）。 |

### 5.2 单元测试验证（rebase 到最新 `main` `82f67cc` 后复跑）

```bash
cmake --build build --target native_register_vararg_test native_register_demand_test native_register_interface_test native_register_stack_test notdec-native-llvm -j8
# build_exit=0
./build/bin/native_register_vararg_test     # exit=0
./build/bin/native_register_demand_test     # exit=0
./build/bin/native_register_interface_test  # exit=0
./build/bin/native_register_stack_test      # exit=0
```

### 5.3 Coreutils 增量复现与 LLVM 22 Verify（从 `001-stack-frame-rewrite-after.bc` 起跑 `--start-stage local-register-ssa`）

| Case | 基线 (`b1dc360`) | 修复后（rebase 前 `8706951` 上） | 修复后（rebase 至 `82f67cc` 后） | `notdec.unknown.*` | LLVM 22 `llvm-as \| opt -passes=verify` |
|---|---:|---:|---:|---:|---:|
| `gcc13/O2/sort` | `reads=56`, `unobserved=49 (dead=49)` | `reads=6`, `unobserved=0 (dead=0)` | `reads=3`, `unobserved=0 (dead=0)` (`RSP=1 ST0=1 ST1=1`) | `0` | `exit=0` |
| `gcc13/O3/sort` | `reads=52`, `unobserved=48 (dead=48)` | `reads=3`, `unobserved=0 (dead=0)` | `reads=3`, `unobserved=0 (dead=0)` (`RSP=1 ST0=1 ST1=1`) | `0` | `exit=0` |
| `gcc13/Os/sort` | `reads=50`, `unobserved=43 (dead=43)` | `reads=6`, `unobserved=0 (dead=0)` | `reads=4`, `unobserved=0 (dead=0)` (`RSI=1 RSP=1 ST0=1 ST1=1`) | `0` | `exit=0` |
| `gcc13/Os/tail` | `reads=7`, `unobserved=2 (dead=2)` | `reads=5`, `unobserved=0 (dead=0)` | `reads=3`, `unobserved=0 (dead=0)` (`R9=2 RSP=1`) | `0` | `exit=0` |

4 个受影响 case 的 142 条 `unobserved (dead)` 寄存器读全部归零，且 `unknowns=0`、无新增任何其他类别寄存器读（`Os/sort` 残余 `RSI=1` 与 `Os/tail` 残余 `R9=2` 均为基线既有的 GCC `-Os` `push` 对齐填充，非本次引入）。

### 5.4 真实 IR 语义抽检

1. **`rpl_fcntl`（`O2/sort` `@FUN_a920`、`O3/sort` `@FUN_129e0`、`Os/sort` `@FUN_95a2`）**：
   - 三个优化等级均正确还原为变参签名 `define internal i32 @FUN_...(i64 %RDI.arg, i64 %RSI.arg, ...) !notdec.vararg`；
   - 入口块生成 `call void @llvm.va_start.p0(...)`，`bb_aa00`/`bb_aa50` 等分支从 `reg_save_area + 16` 正确读取第 3 个可变参数并传给 `@fcntl`；
   - 全部 6 处调用点均精确传入 3 个实参，调用者（`FUN_e460`/`FUN_eac0`/`FUN_12680` 等）均恢复干净签名且无死读。
2. **`O2/sort` 跨寄存器搬运返回指针（`@FUN_9db0` → `bb_52dd` → `@FUN_f770`）**：
   - `@FUN_9db0(i64 %RDI.arg, i64 %RSI.arg)` 保持 64 位返回值 `i64`（未被截断为 `i32`），`bb_52dd` 将两次返回的 64 位指针 `%354`、`%353` 完整传入变参函数 `@FUN_f770(i64, ...)`，且无任何 `RAX.clobber_read`。
3. **`Os/sort` `@FUN_7de7`（`bb_53ad`）与 `Os/tail` `@FUN_6461`（`bb_3555`）**：
   - 均为干净 `call void @FUN_...()` + `unreachable`，调用前不再残留死 `notdec.partial_write.*(@RAX)` 或 `RAX.clobber_read`。
4. **`Os/tail` `close_fd`（`@FUN_8474`）及调用链（`@FUN_5c35`、`@FUN_99df`）**：
   - `@FUN_8474` 恢复干净 2 形参签名 `define internal void @FUN_8474(i64 %RDI.arg, i64 %RSI.arg)`，无 `%R10.arg`；错误分支正确调用 `@error(i64 0, i64 %RSI.arg.wide, i64 %6, i64 %5, i64 0)`；`@FUN_5c35` 与 `@FUN_99df` 均无残留 `R10` 寄存器读。
