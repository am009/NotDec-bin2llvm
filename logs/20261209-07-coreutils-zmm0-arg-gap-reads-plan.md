# 20261209-07 Coreutils ZMM0.arg.gap_read (offset 32, i32) 残留寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`ZMM0` 寄存器的 `notdec.partial_read.i512.i32(ptr nonnull @ZMM0, i64 32)`（`%ZMM0.arg.gap_read`，终结 sink 为 `control`/`external`/`store`）
- **受影响范围**：`6` 个 case 共 `12` 条 `ZMM0` 读（每 case 均恰好 2 条）：
  - `gcc13/O2/tail`（总 3 读：仅剩 2 条 `ZMM0` + 1 条 `RSP`）
  - `gcc13/Os/tail`（2 条 `ZMM0`）
  - `gcc13/O2/ls`、`gcc13/O3/ls`、`gcc13/Os/ls`（各 2 条 `ZMM0`）
  - `gcc13/O2/sort`（2 条 `ZMM0`）
- **建议分支名**：`fix/zmm0-arg-gap-reads`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O2/tail` 的 `audit.txt`：
```text
Native register read audit: reads=3 entry=1 range_entry=2 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 control=2 external=2 store=3
  units: RSP=1 ZMM0=2
  vararg consumers:
```

代表性残留读：
- `O2/tail`：`FUN_6770:%ZMM0.arg.gap_read`、`FUN_6ca0:%ZMM0.arg.gap_read`（均为 `call i32 @notdec.partial_read.i512.i32(ptr nonnull @ZMM0, i64 32)`）
- `O2/ls`：`FUN_16a50:%ZMM0.arg.gap_read`、`FUN_b590:%ZMM0.arg.gap_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/tail/out.ll

# 1. 查看审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 ZMM0 残留读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6770:%ZMM0.arg.gap_read'
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6ca0:%ZMM0.arg.gap_read'

# 3. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,Os --cases tail \
  --run-id repro-zmm0-gap --jobs 2 --start-stage local-register-ssa
```

## 3. Reviewer 根因分析与架构判定

### 3.1 样本核实与汇编/IR 证据

复核 `runs/20261209-wave1-gcc13-smoke14-b1dc360` 全部 14 个样本：实际含 `ZMM0.arg.gap_read` 的 6 个 case 为 `gcc13/O2/tail`、`gcc13/Os/tail`、`gcc13/O2/ls`、`gcc13/Os/ls`、`gcc13/O2/sort`、`gcc13/Os/sort`（原分诊记录中 `O3/ls` 实际为 `Os/sort`，`O3/ls` 本身无 ZMM 读），每 case 均恰好 2 条 `ZMM0[32:32]` 残留读，全部来自 gnulib `hash.c` 的同一调用模式。

以 `gcc13/O2/tail` 为例：
- **反汇编语义**：
  - `FUN_5930`（gnulib `compute_bucket_size`，经 GCC IPA-SRA 拆参为 `(size_t, bool, float)`）：`0x5947 divss %xmm0, %xmm1`、`0x5a4a divss %xmm0, %xmm1`，只读单精度浮点 `ZMM0[0:32]`。
  - `FUN_6770`（`hash_rehash`）`0x679d movss 0x8(%r13), %xmm0` 与 `FUN_6ca0`（`hash_initialize`）`0x6cd7 movss 0x533d(%rip), %xmm0`：两者均加载 32 位 `float` 后调用 `FUN_5930`。
- **Phase 1（`001-stack-frame-rewrite-after.bc` → `002-local-register-ssa-after.bc`）**：
  - `FUN_5930` 的 `!notdec.register.summary` 准确算出 `ZMM0` 的 `may_use_entry=true, may_use_entry_mask=0xFFFFFFFF`（仅 `[0:32)`）。
  - `FunctionBuilder::emitCallEvidence`（`lib/passes/register/FunctionBuilderSsa.cpp:1250-1274`）按 callee 的 `MayUseEntryMask` 过滤调用点范围，在 `FUN_6770` 和 `FUN_6ca0` 仅发出 `call void @notdec.reg.call_in.i32(ptr nonnull @ZMM0, i64 0, i32 ..., i64 ...)`。
- **Phase 2（`NativeRegisterDemandAnalysis`）**：
  - `FUN_5930` 的 `EntryDemanded` 同样仅为 `ZMM0[0:32]`。
- **Phase 3（`RegisterSignatureSlots.cpp` → `NativeRegisterInterfaceRewrite`）**：
  - `shapeForInternalFunction`（`lib/passes/register/RegisterSignatureSlots.cpp:699-705`）将 `paramMask = 0xFFFFFFFF` 传入 `floatSlotForLiveMask`（`lib/passes/register/RegisterSignatureSlots.cpp:390-409`）。
  - SysV x86-64 `!notdec.abi` 中浮点参数槽 `XMM0_Qa` 的范围是 `minsize=4, maxsize=8, offset=0`，`abiRegisterSlot`（`lib/passes/register/RegisterEliminationModel.cpp:790-804`）把 `abiSlot.SizeBits` 设为最大宽度 `64`。
  - **精确根因**：`floatSlotForLiveMask`（`lib/passes/register/RegisterSignatureSlots.cpp:400-408`）校验 `liveMaskFitsSlot(liveMask, abiSlot, registerBits)` 通过后，完全忽略了 `liveMask` 的实际最高有效位宽，直接调用 `floatTypeForSlot(context, abiSlot)` 按 `abiSlot.SizeBits`（64 位）返回 `double`（`SizeBits = 64`）。
  - 结果 `FUN_5930` 被错建成 `double %ZMM0.arg`（函数体入口立刻 `bitcast double -> i64; trunc i64 -> i32` 丢弃高 32 位），而 `FUN_6770` / `FUN_6ca0` 调用点通过 `buildArgForSlot` → `assembleRange`（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:1939-1962, 2607-2637`）需要拼装 `[0:64)`，面对 Phase 1 仅覆盖 `[0:32)` 的 `call_in`，只能对 `[32:64)` 生成 `%ZMM0.arg.gap_read = call i32 @notdec.partial_read.i512.i32(@ZMM0, 32)`。
  - 这与整数标量槽的历史问题完全对称：`RegisterSignatureSlots.cpp:69-101` 的 `naturalAbiEnvelope` 已为整数槽按 `liveMask` 的最高活跃位收口到自然 ABI 宽度（`i8`/`i16`/`i32`/`i64`），但 `floatSlotForLiveMask` 漏了同样的位宽收口。

### 3.2 架构影响判定

本问题属于 Phase 3 签名槽位宽选择的纯 Bug 修复，**不涉及** `Arch2.md` 分析阶段的增减，按 `workflow/Reviewer.md` 阶段 D 情况 1 处理（审后 `rebase main` + `MERGE-LOCK` fast-forward 合流并释放 worktree）。

## 4. 修复规划与工单规格

### 4.1 修改方案与 Soundness 护栏

- **允许修改的文件白名单**：
  1. `lib/passes/register/RegisterSignatureSlots.cpp`（`floatSlotForLiveMask`，约 L390-410）
  2. `tests/native_register_interface_test.cpp`（新增正/负例单元测试并挂入 `main()`，约 L4525-4582）

- **精确修改规格（`floatSlotForLiveMask`）**：
  - 保留既有 `unitByName` 与 `liveMaskFitsSlot(liveMask, abiSlot, registerBits)` 校验；
  - 对非 x87 且最大槽宽 `abiSlot.SizeBits <= 64` 的 IEEE 标量浮点 ABI 槽（如 `XMM0..7` → `ZMM0..7`，排除 `ST0` 等 80 位 x87 寄存器）：
    计算相对槽起点的最高有效位宽 `activeBits`：
    ```cpp
    unsigned slotBits = abiSlot.SizeBits;
    if (slotBits <= 64 && !isX87StackRegisterName(abiSlot.UnitName)) {
      llvm::APInt trimmed = liveMask.zextOrTrunc(registerBits);
      llvm::APInt relative = abiSlot.OffsetBits == 0
                                 ? trimmed
                                 : trimmed.lshr(abiSlot.OffsetBits);
      unsigned activeBits = relative.getActiveBits();
      if (activeBits != 0 && activeBits < slotBits) {
        slotBits = activeBits;
      }
    }
    llvm::Type *type = floatTypeForSizeBits(context, slotBits);
    ```
  - Soundness 护栏：
    1. `activeBits <= 32` → `float`（`signatureSlotFromAbi` 自动将 `slot.SizeBits` 置为 `32`），覆盖 `float` 传参/返回及仅观察低 32 位内掩码（如 `fabsf` 掩码 `0x7fffffff`、`signbit` 掩码 `0x80000000`）；
    2. `32 < activeBits <= 64` → `double`（`SizeBits = 64`），包括 64 位 `double` 及仅观察高 32 位（如 `double` 符号位 bit 63）的场景，绝不误窄化；
    3. `ST0`（80 位 `x86_fp80`，`slotBits == 80` 且 `isX87StackRegisterName` 为真）保持 `x86_fp80`，绝不按低 32/64 位转成 IEEE `float`/`double`；
    4. 超出 `abiSlot` 的向量掩码（如 128 位）仍由 `liveMaskFitsSlot == false` 走原有整数 range 槽回退，不受影响；
    5. `NativeRegisterInterfaceRewrite` 中 `bitsOf` / `bitsToSlot` / `assembleRange` / `rewriteCallOuts` / `buildReturnValue` 均按 `slot.SizeBits` 驱动，与 `float`（32 位）天然对齐。

### 4.2 单元测试规格（`tests/native_register_interface_test.cpp`）

新增 3 个聚焦端到端单测（覆盖 `NativeLocalRegisterSSA` + `NativeRegisterInterfaceRewrite`）：
1. **正例（32 位 `float` 参数不扩成 `double`、无 `ZMM0.arg.gap_read`）**：
   - 构造 `ZMM0`（`i512`）与 `XMM0_Qa`（`minsize=4, maxsize=8, metatype=float`）ABI；
   - `callee` 通过 `partial_read.i512.i32(@ZMM0, 0)` 读低 32 位做 `bitcast -> float` 运算（`fadd float`）并写入 sink；
   - `caller` 通过 `partial_write.i512.i32(@ZMM0, val, 0)` 写低 32 位（再模拟 `movss` 清零 `[32:128)`）后调用 `callee`；
   - 断言：`callee` 形参类型为 `float`（非 `double`），调用点传 `float`，`caller` 与 `callee` 均无 `@ZMM0` 读或 `ZMM0.arg.gap_read`，LLVM verify 通过。
2. **正例（32 位 `float` 返回值不扩成 `double`、无 `gap_read`）**：
   - `callee` 仅通过 `partial_write.i512.i32(@ZMM0, val, 0)` 写低 32 位；`caller` 通过 `partial_read.i512.i32(@ZMM0, 0)` 读回并存 sink；
   - 断言：`callee` 返回类型为 `float`，调用点无 `ZMM0` 残留读，LLVM verify 通过。
3. **负例（64 位 `double` 或高 32 位被观察时保持 `double`）**：
   - `callee` 通过 `partial_read.i512.i64(@ZMM0, 0)` 读低 64 位（或测试 bit 63 符号位）并存 sink；`caller` 写 64 位后调用；
   - 断言：`callee` 形参类型为 `double`（不误窄成 `float`），无 `ZMM0` 残留读，LLVM verify 通过。

### 4.3 执行工单

- **工单 T1**：在 worktree `NotDec-bin2llvm1`（分支 `fix/zmm0-arg-gap-reads`）委派 `dsh` 实施上述 `RegisterSignatureSlots.cpp` 修改与 3 个单测，轻量编跑 `native_register_interface_test`、`native_register_demand_test`、`native_register_core_test`、`native_register_stack_test`、`native_register_vararg_test`。
- **Reviewer 复核**：审计 `git diff`，独立复跑单测、增量重链 `notdec-native-llvm`，验证全部 6 个 coreutils 受影响样本（`O2/Os` `tail`/`ls`/`sort`）`ZMM0` 读归零 + LLVM 22 `llvm-as` & `opt -passes=verify` + 抽检 `FUN_5930`/`FUN_6770`/`FUN_6ca0` IR 语义。

## 5. 执行与验收记录

### 5.1 改动摘要（由 `dsh` 在 `worktrees/NotDec-bin2llvm1` 实施，Reviewer 审阅通过）

- `lib/passes/register/RegisterSignatureSlots.cpp`（`floatSlotForLiveMask`）：
  在 `liveMaskFitsSlot` 通过后，对 `abiSlot.SizeBits <= 64 && !isX87StackRegisterName(abiSlot.UnitName)` 的标量浮点 ABI 槽计算 `liveMask` 相对槽起点的最高活跃位 `activeBits`，以 `min(activeBits, abiSlot.SizeBits)` 传给 `floatTypeForSizeBits` 选出 `float`（`<= 32`）或 `double`（`33..64`），保留 80 位 x87 `ST0`（`x86_fp80`）与高 32 位被观察的 `double` 不受影响。
- `tests/native_register_interface_test.cpp`：
  新增 `attachXmm0FloatTestAbi` 与 3 个端到端单测并注册进 `main()`：
  1. `testFloat32ZmmParamStaysFloatWithoutGapRead`（正例：32 位 `float` 参数保持 `float`、零 `ZMM0.arg.gap_read`）
  2. `testFloat32ZmmReturnStaysFloatWithoutGapRead`（正例：32 位 `float` 返回值保持 `float`、零寄存器读）
  3. `testDouble64ZmmParamStaysDouble`（负例：仅观察 bit 63 时保持 `double`、不误窄化）

### 5.2 单元测试复核

在 `worktrees/NotDec-bin2llvm1` 独立复跑全部相关三阶段单测（均退出 0）：
- `native_register_interface_test`：PASS
- `native_register_demand_test`：PASS
- `native_register_stack_test`：PASS
- `native_register_vararg_test`：PASS
- `native_register_localssa_test`：PASS
- `native_register_audit_test`：PASS
- `native_interface_materialize_test`：PASS
- `native_interface_closure_test`：PASS
- `native_register_read_provenance_test`：PASS

### 5.3 Coreutils 全部 6 个受影响样本与 Fortune 验收

均从 `000-instcombine-after.bc`（`--start-stage stack-frame-rewrite --config default-pipeline.json`，与基准 run 完全一致）增量重跑，全部通过 LLVM 22 `llvm-as` 与 `opt -passes=verify`（退出 0），且 `notdec.unknown` 均为 `0`：

| 样本 | 修复前 reads（ZMM0） | 修复后 reads（ZMM0） | verify | unknowns |
|---|---:|---:|---|---:|
| `gcc13/O2/tail` | 3 (`ZMM0=2`) | **1 (`ZMM0=0`)** | OK | 0 |
| `gcc13/Os/tail` | 7 (`ZMM0=2`) | **5 (`ZMM0=0`)** | OK | 0 |
| `gcc13/O2/ls` | 16 (`ZMM0=2`) | **14 (`ZMM0=0`)** | OK | 0 |
| `gcc13/Os/ls` | 43 (`ZMM0=2`) | **41 (`ZMM0=0`)** | OK | 0 |
| `gcc13/O2/sort` | 56 (`ZMM0=2`) | **54 (`ZMM0=0`)** | OK | 0 |
| `gcc13/Os/sort` | 50 (`ZMM0=2`) | **48 (`ZMM0=0`)** | OK | 0 |
| **合计（6 样本）** | **175 (`ZMM0=12`)** | **163 (`ZMM0=0`)** | **6/6 OK** | **0** |

补充对照 `fortune`：
- `fortune-x86_64`：`reads=0`（verify OK）
- `fortune-i386`：`reads=11`（`entry=11, range_entry=0`，verify OK）

### 5.4 真实 IR 语义抽检

在 `gcc13/O2/tail` 产物中抽检 `FUN_5930`（`compute_bucket_size`）及其两个调用点 `FUN_6770`（`hash_rehash`）与 `FUN_6ca0`（`hash_initialize`）：
- `FUN_5930` 签名还原为 `define internal i64 @FUN_5930(i64 %RDI.arg, i8 %RSI.arg, float %ZMM0.arg)`，入口无任何 `double -> i64 -> trunc i32` 冗余转换，直接执行 `%2 = fdiv float %1, %ZMM0.arg`，与反汇编 `0x5947 divss %xmm0, %xmm1` 完全一致；
- `FUN_6770` 与 `FUN_6ca0` 调用点直接 `load float` 并传 `float` 实参（`call i64 @FUN_5930(i64 ..., i8 ..., float ...)`），`%ZMM0.arg.gap_read`、`zext/shl/or/bitcast double` 全部消失；
- 其余 5 个样本中的同类函数（`Os/tail:FUN_5ad6`、`O2/ls:FUN_168f0`、`Os/ls:FUN_11868`、`O2/sort:FUN_8c10`、`Os/sort:FUN_7d17`）均一致还原为 `(i64 %RDI.arg, i8 %RSI.arg, float %ZMM0.arg)`。


