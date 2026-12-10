# 20261210-04 Coreutils unknown 外部调用残留（numfmt i80 / cksum i64）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases；全 run `unknown_calls=9` 全部落在本类）
- **问题类别**：最终 IR 中仍有 `call @notdec.unknown.*` 占位调用（寄存器值未被接口值/寄存器读承载、直接落 unknown），与残留寄存器读计数口径不同但同属值来源未闭合
- **受影响范围**：4 个 case 共 9 次 unknown 调用：`O0/cksum`(2 次 `unknown.i64`，`reads_total=0`)、`O2/numfmt`(2 次 `unknown.i80`)、`O3/numfmt`(2 次 `unknown.i80`)、`Os/numfmt`(3 次 `unknown.i80`)。注：`Os/numfmt` 同时有 106 条寄存器读与 12 条 `unobserved` R8 读，与本类同 binary 共现，但本类只登记 unknown 调用本身，其余读另行归类（见 `20261210-07` 待派发日志中 numfmt 部分）；Reviewer 若发现同根可一并说明。
- **建议分支名**：`fix/unknown-numfmt-cksum-wave3`

## 1. 问题现象与关键指标

`out.ll` 中的 unknown 调用点（Dispatcher 只读抽取）：

```text
# Os/numfmt（FUN_6024）
%register_1120_10_in = call i80 @notdec.unknown.i80()
%register_1130_10_in = call i80 @notdec.unknown.i80()
%register_1120_10_in2107 = call i80 @notdec.unknown.i80()

# O2/numfmt 同函数形态（FUN_6024 两次）；O3/numfmt 同

# O0/cksum（FUN_1c445；该 case reads_total=0）
%unique_7500_8_in = call i64 @notdec.unknown.i64()
%unique_7500_8_in152 = call i64 @notdec.unknown.i64()
```

`summary.tsv` 对应行：`gcc13/O0/cksum unknown_calls=2 reads_total=0`、`gcc13/O2/numfmt unknown_calls=2`、`gcc13/O3/numfmt unknown_calls=2`、`gcc13/Os/numfmt unknown_calls=3`；全 run 其余 424 cases `unknown_calls=0`。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/Os/numfmt/out.ll

# 1. 审计总览（unknown 不在 audit 计数内，需配合下行 grep）
"$TOOL" "$OUT" --register-read-audit
grep -n "notdec.unknown" "$OUT"

# 2. 复现单 case（cksum 为最小例：仅 unknown、无寄存器读）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0 --cases cksum \
  --run-id repro-unknown-wave3 --jobs 1 --start-stage stack-frame-rewrite
grep -n "notdec.unknown" /sn640/NotDec-bin2llvm-Bench/runs/repro-unknown-wave3/cases/gcc13/O0/cksum/out.ll
```

## 3. Reviewer 根因分析（阶段 A）

对受影响的 4 个 case（`gcc13/O0/cksum`、`gcc13/{O2,O3,Os}/numfmt`，共 9 条 `notdec.unknown.*` 调用）结合 `out.ll`、`lift.stderr`、反汇编（`objdump`）与 SLEIGH p-code（`notdec-sleigh-pcode` / `notdec-sleigh-llvm`）排查后，确认全部 9 条 `notdec.unknown` 均非寄存器消除三阶段遗漏，而是**p-code 提升层（`PcodeLowerer`）的两个独立 bug**（均在 `lib/core/PcodeLowererOps.cpp:151` 的 `unknownValueAt(..., valueName(varnode) + "_in")` 兜底分支落成 `notdec.unknown`）：

### 3.1 根因 1：`O0/cksum` 的 2 条 `notdec.unknown.i64` —— `unique` 临时空间不支持子切片读与重叠写失效

- **真实反汇编与语义**（`gcc13/O0/cksum` `FUN_1c445`）：
  - `0x1c4ee: vmovq xmm0, QWORD PTR [rbp-0x10510]`（装载 CRC32 折叠常量 `0xe8a45605` 到 `xmm0` 低 64 位）后接 `0x1c4f6: vpinsrq xmm0, xmm0, rax, 0x1`（把 `0xc5b9cd4c` 插入高 64 位）；
  - `0x1c523: vmovq xmm0, QWORD PTR [rbp-0x10520]`（装载 `0xe6228b11`）后接 `0x1c52b: vpinsrq xmm0, xmm0, rax, 0x1`（插入 `0x8833794c`）。
- **SLEIGH p-code**：
  ```text
  (unique,0x6b00,8) = LOAD (const,...,8) (unique,0x4800,8)
  (unique,0x7500,16) = INT_ZEXT (unique,0x6b00,8)
  (register,0x1200,64) = INT_ZEXT (unique,0x7500,8)
  ```
  SLEIGH 先写 16 字节 `(unique, 0x7500, 16)`，紧接着读其低 8 字节子切片 `(unique, 0x7500, 8)`。
- **精确代码根因**：
  - `lib/core/PcodeLowererOps.cpp:98-101`（`PcodeLowerer::read`）与 `lib/core/PcodeLowererOps.cpp:270`（`PcodeLowerer::write`）仅按精确三元组 `varnodeKey(varnode)`（`space:offset:size`）存取 `Values`；
  - 读 `(unique, 0x7500, 8)` 在 `Values` 中找不到精确键 `"unique:7500:8"`（只存在 `"unique:7500:16"`），于是穿透到 L151 生成 `%unique_7500_8_in = call i64 @notdec.unknown.i64()`，静默丢弃了原本装载的 64 位 CRC 常量；
  - 同时，若同块内先写过窄 `unique`（如 `(unique, 0x7500, 8)`）、后续指令又写宽 `unique`（如 `(unique, 0x7500, 16)`），不做重叠区间失效还会命中前一条指令残留的陈旧精确键。

### 3.2 根因 2：`{O2,O3,Os}/numfmt` 的 7 条 `notdec.unknown.i80` —— x87 窗口模型未支持 `FCMOVcc` 指令家族

- **真实反汇编与语义**（全部 7 处均为 `fcmovbe st, st(2)` / `fcmovbe st, st(3)`，用于实现 `long double` 绝对值 `fabsl(x)` 等条件选择）：
  - `Os/numfmt` `FUN_6024`：`0x675d: fcmovbe st, st(2)`、`0x6a4d: fcmovbe st, st(3)`、`0x6b35: fcmovbe st, st(2)`；
  - `O2/numfmt` `FUN_6024`：`0x7e6f: fcmovbe st, st(3)`、`0x843c: fcmovbe st, st(2)`；
  - `O3/numfmt` `FUN_6024`：`0x85af: fcmovbe st, st(3)`、`0x94b9: fcmovbe st, st(2)`。
- **SLEIGH p-code**（全部 8 条 x87 条件移动 `FCMOVB`/`FCMOVE`/`FCMOVBE`/`FCMOVU`/`FCMOVNB`/`FCMOVNE`/`FCMOVNBE`/`FCMOVNU` 均具有同一结构）：
  ```text
  ... flag boolean ops on CF(0x200) / PF(0x202) / ZF(0x206) ...
  CBRANCH (ram, next_insn, ptrSize) <skip_cond>
  (register,0x1100,10) = COPY (register,0x1100 + i*0x10,10)
  ```
- **精确代码根因**：
  - `lib/core/PcodeLowererX87.cpp:6-413`（`PcodeLowerer::classifyX87ByMnemonic`）未识别 `FCMOVB`/`FCMOVE`/`FCMOVBE`/`FCMOVU`/`FCMOVNB`/`FCMOVNE`/`FCMOVNBE`/`FCMOVNU`，触发 `warning: x87 instruction FCMOVBE at ... was not lowered into the x87 window model`；
  - 未入窗口模型的 `FCMOVcc` 退回普通 p-code lowering：由于 x87 窗口模型（`lib/core/PcodeToLLVMSupport.cpp:100-147`）只为 `ST0`/`ST1` 建 `RegisterStorage`，深层槽位 `ST2..ST7`（`0x1120..0x1170`）仅通过 `@notdec.x87.peek`/`poke` 访问，普通 lowering 读 `(register, 0x1120, 10)` 或 `(register, 0x1130, 10)` 时在 `Registers->read` 返回 `nullptr`，落入 `PcodeLowererOps.cpp:151` 生成 `%register_1120_10_in` / `%register_1130_10_in = call i80 @notdec.unknown.i80()`；
  - 连带发现：若将 `FCMOVcc` 纳入 `X87Groups` 并直接 lower 为单块内 `select i1 %cond, x86_fp80 %slot, x86_fp80 %st0`，则 `lib/core/PcodeLowererCfg.cpp:132-187`（`buildBasicBlocks`）在扫描 `isTerminator(op.Opcode)` 时必须跳过 `X87Groups` 覆盖的 `[spec.Start, spec.End)` 区间，否则 `FCMOVcc` 内部的 `CBRANCH` 会把指令拆成两个基本块，导致后半段的 `ST0 = COPY ST(i)` 仍被独立 lower 一遍。
  - 注：`Os/numfmt` 中的 106 条寄存器读与 12 条 `unobserved` `R8` 读属于不同根因，不在本单修改范围；另在 `lift.stderr` 中观察到 `fdiv st(2), st` 等目标非 `ST0` 的 x87 指令未入窗口模型，其不产生 `notdec.unknown`，亦不在此越界扩展。

### 3.3 架构影响判定

- **不涉及 `Arch2.md` 分析阶段的增减**（纯提升层 Bug 修复，按 `workflow/Reviewer.md` 阶段 D 情况 1 处理）。
- 注：因修复位于 p-code lifting 层（`stack-frame-rewrite` 之前），基准复现验证须不带 `--start-stage` 重新 lift 目标二进制，使新 lifting 生效。

## 4. 修复规划与工单规格（阶段 B）

### 4.1 允许修改的文件白名单

1. `lib/core/PcodeToLLVMInternal.h`（参考行号：`40-125`、`315-332`、`465-475`、`570-585`）
2. `lib/core/PcodeLowererCore.cpp`（参考行号：`64-72`、`458-468`）
3. `lib/core/PcodeLowererCfg.cpp`（参考行号：`130-190`）
4. `lib/core/PcodeLowererOps.cpp`（参考行号：`95-153`、`265-275`）
5. `lib/core/PcodeLowererX87.cpp`（参考行号：`250-310`、`924-1015`、`1157-1215`）
6. `tests/pcode_to_llvm_test.cpp`（末尾新增单测并注册到 `main()`）

### 4.2 具体改动规格

1. **修复 1：`unique` 空间子切片读与重叠写失效（`PcodeToLLVMInternal.h` / `PcodeLowererCore.cpp` / `PcodeLowererOps.cpp`）**
   - 在 `PcodeLowerer` 中维护 `unique` 区间缓存 `struct UniqueCachedRange { uint64_t Offset = 0; uint32_t Size = 0; llvm::Value *Value = nullptr; }; std::vector<UniqueCachedRange> UniqueRanges;`，并封装 4 个辅助方法：`cacheValue`、`lookupCachedValue`、`clearCachedValues`、`replaceCachedValue`。
   - `clearCachedValues()` 清空 `Values` 与 `UniqueRanges`（替换 `PcodeLowererCore.cpp:69` 的 `Values.clear()`）；`replaceCachedValue(oldValue, newValue)` 同步更新 `Values` 与 `UniqueRanges`（替换 `PcodeLowererCore.cpp:461-465`）。
   - `cacheValue(varnode, value)`（替换 `PcodeLowererOps.cpp:270`）：若 `varnode.Space == "unique" && varnode.Size > 0`，先删除 `UniqueRanges` 中所有与 `[Offset, Offset + Size)` 字节区间重叠的旧条目（并同步从 `Values` 中擦除对应精确键），再追加新条目并写入 `Values[varnodeKey(varnode)] = value`。
   - `lookupCachedValue(varnode)`（替换 `PcodeLowererOps.cpp:98-101`）：
     1) 先精确查 `Values.find(varnodeKey(varnode))`，命中直接返回 `visibleCachedValue(varnode, it->second)`；
     2) 未命中且 `varnode.Space == "unique" && varnode.Size > 0` 时，在 `UniqueRanges` 中查找覆盖 `[varnode.Offset, varnode.Offset + varnode.Size)` 的最窄条目（防无符号溢出：`entry.Size >= varnode.Size && varnode.Offset >= entry.Offset && (varnode.Offset - entry.Offset) <= entry.Size - varnode.Size`）；
     3) 构造覆盖 varnode 调用 `visibleCachedValue(covering, best->Value)` 确保支配/跨内部块 PHI 合法，再按字节序计算位移：`byteShift = (CurrentProgram && CurrentProgram->IsBigEndian) ? (best->Size - (varnode.Offset - best->Offset) - varnode.Size) : (varnode.Offset - best->Offset)`，非零则 `CreateLShr`，再 `CreateTrunc` 到 `intType(varnode.Size)` 返回。
   - **Soundness 护栏**：仅在 `unique` 空间做子切片提取；写重叠区间必先失效旧条目，杜绝跨指令陈旧精确键命中；读取非覆盖/部分覆盖区间时返回 `nullptr` 保守退回原路径，不伪造未定义位。

2. **修复 2：x87 窗口模型支持全部 8 条 `FCMOVcc` 指令（`PcodeToLLVMInternal.h` / `PcodeLowererCfg.cpp` / `PcodeLowererX87.cpp`）**
   - 在 `X87WindowKind` 新增 `CondMove`；在 `X87WindowSpec` 新增 `enum class CondMoveKind { B, E, BE, U, NB, NE, NBE, NU } CondMove = CondMoveKind::B;`；在 `PcodeLowerer` 声明 `bool lowerX87CondMove(const X87WindowSpec &spec, std::string &errorMessage);`。
   - 在 `PcodeLowererX87.cpp::classifyX87ByMnemonic` 中识别全部 8 个助记符（`FCMOVB` / `FCMOVE` / `FCMOVBE` / `FCMOVU` / `FCMOVNB` / `FCMOVNE` / `FCMOVNBE` / `FCMOVNU`）：用现有 `stIndexFromSt0WriteCopy(program, start, end)` 提取源槽位 `SlotIndex`（`0..7`），未命中则保守返回 `std::nullopt`（遵循 `docs/MatchingCompiler.md` 要么完整命中要么整体放弃原则）。
   - 在 `PcodeLowererCfg.cpp::buildBasicBlocks` 的两条终止符扫描循环（`usesNativeCfg()` L132-167 与 `!usesNativeCfg()` L171-187）开头跳过 `X87Groups` 区间（`if (auto x87It = X87Groups.find(index); x87It != X87Groups.end()) { index = x87It->second.End - 1; continue; }`），防止 `FCMOVcc` 内部 `CBRANCH` 把指令拆块。
   - 在 `PcodeLowererX87.cpp::lowerX87Window` 中，当 `spec.Kind == X87WindowKind::CondMove` 时跳过前置 `lowerOp` 循环（避免下放 `CBRANCH` 与内部临时 flag op），直接派发到 `lowerX87CondMove`。
   - 实现 `lowerX87CondMove`：
     - `spec.SlotIndex == 0` 直接返回 `true`（`fcmovcc st(0), st(0)` 为无操作）；
     - 复用 x86 EFLAGS 偏移（`0x200`=CF、`0x202`=PF、`0x206`=ZF，与 `lowerX87Compare` 一致）通过 `asCondition(read(flagVarnode(...)))` 构造严格符合 Intel SDM 的移动条件：
       - `B`: `cf`、`E`: `zf`、`BE`: `cf | zf`、`U`: `pf`
       - `NB`: `!cf`、`NE`: `!zf`、`NBE`: `!(cf | zf)`、`NU`: `!pf`
     - 读取 `st0 = readX87ST(0)` 与 `slot = readX87Slot(spec.SlotIndex)`（`i==1` 读窗口 `ST1`，`i>=2` 走 `@notdec.x87.peek(i8 i)`），发射 `Builder.CreateSelect(cond, slot, st0)` 并 `writeX87ST(0, selected)`。
   - `x87BlockDepthDelta` 中 `CondMove` 走 `default`（`spec.Pops == false`，深度增量 `0`），使精确深度分析 `computeX87BlockDepths` 也可正常穿透 `FCMOVcc`。
   - **Soundness 护栏**：严格按 Intel SDM 判定条件（不复用 SLEIGH 中可能存在逻辑偏差的 `FCMOVNBE` p-code）；`stIndexFromSt0WriteCopy` 失败时整体跳过；`notdec.x87.peek` 仅读不修改栈状态，无副作用异常风险。

### 4.3 单元测试规格（`tests/pcode_to_llvm_test.cpp`）

1. **正例 1（`unique` 低位与非零偏移子切片读）**：写 16 字节 `(unique, 0x7500, 16) = zext(i64)`，依次读低 8 字节 `(unique, 0x7500, 8)` 与高 8 字节 `(unique, 0x7508, 8)` -> 无 `notdec.unknown`，低位截断且高位右移 64 后截断，LLVM verifier 通过；额外验证大端模式（`IsBigEndian = true`）下偏移计算方向正确。
2. **正例 2（`unique` 重叠写失效）**：先写 `(unique, 0x7500, 8) = const 0x1111`，再写 `(unique, 0x7500, 16) = const 0x2222`，再读 `(unique, 0x7500, 8)` -> 必须拿到新值 `0x2222` 而非陈旧 `0x1111`，无 `notdec.unknown`。
3. **负例 1（`unique` 未被完全覆盖读）**：先写 `(unique, 0x7500, 8)` 再读 `(unique, 0x7500, 16)`（超宽）或 `(unique, 0x7504, 8)`（部分越界） -> 保守退回 `notdec.unknown`（不伪造高位），LLVM verifier 通过。
4. **正例 3（`FCMOVBE` 深槽 `ST2`/`ST3` 在 native CFG 下不拆块且走 `peek` + `select`）**：在 `usesNativeCfg()` 模式下构造含 `CBRANCH` 的 `FCMOVBE st, st(2)` 与 `FCMOVNBE st, st(3)`（后接后续指令） -> 不拆内部块、无 `notdec.unknown.i80`、生成 `@notdec.x87.peek(i8 2)` / `@notdec.x87.peek(i8 3)` 与 `select i1 ..., x86_fp80`、写回 `@ST0`、验证 `FCMOVNBE` 条件为 `!(CF|ZF)`（非 `CF&ZF`）、LLVM verifier 通过。
5. **正例 4（`FCMOV*` `st(1)` 与 `st(0)`）**：`FCMOVB st, st(1)` 读窗口 `@ST1` 不调用 `notdec.x87.peek`；`FCMOVBE st, st(0)` 为 no-op，不读 flags 也不调用 `peek`；LLVM verifier 通过。
6. **负例 2（畸形 `FCMOVBE` 缺 `ST0 = COPY ST(i)`）**：`classifyX87ByMnemonic` 保守放弃，不误改写。

### 4.4 工单拆分

- 本次两项修复均集中在 `lib/core/PcodeLowerer*` 与 `tests/pcode_to_llvm_test.cpp`，规模小且相互正交，合并为单个聚焦工单 `T1` 委派 `dsh` 实施，先轻量编跑 `pcode_to_llvm_test` 验收；随后由 Reviewer 审计 diff、构建 `notdec-native-llvm` 并对 `O0/cksum` 与 `{O2,O3,Os}/numfmt` 全量 re-lift 复测验收。

## 5. 执行与验收记录（阶段 C）

### 5.1 改动摘要（工单 `T1`，`dsh` session `session-37193af9-7617-4465-b419-b8fe0c01e7a8`）

1. **`lib/core/PcodeToLLVMInternal.h` / `lib/core/PcodeLowererCore.cpp` / `lib/core/PcodeLowererOps.cpp`**：
   - 新增 `UniqueCachedRange` / `UniqueRanges` 与 `cacheValue` / `lookupCachedValue` / `clearCachedValues` / `replaceCachedValue`，对 `unique` 空间实现重叠写失效（防 `uint64_t` 溢出减法判定）与覆盖子切片按字节序 `lshr` + `trunc` 提取（通过 `visibleCachedValue` 保证支配/跨内部块 PHI 合法）。
2. **`lib/core/PcodeToLLVMInternal.h` / `lib/core/PcodeLowererCfg.cpp` / `lib/core/PcodeLowererX87.cpp`**：
   - 新增 `X87WindowKind::CondMove`、`X87WindowSpec::CondMoveKind`（8 条 `FCMOVcc`）与 `lowerX87CondMove`（严格按 Intel SDM `CF`/`PF`/`ZF` 条件生成 `readX87Slot` + `select` 并写回 `ST0`；`st(0)` 自移动为无操作）；
   - `buildBasicBlocks` 两条终止符扫描循环均跳过 `X87Groups` 区间，防止 `FCMOVcc` 内部 `CBRANCH` 拆块；`lowerX87Window` 对 `CondMove` 跳过前置 `lowerOp`。
3. **`tests/pcode_to_llvm_test.cpp`**：
   - 新增 6 个正/负例单测：`testUniqueSubSliceReadExtractsLowAndHighSlices`（小端+大端）、`testUniqueOverlappingWriteInvalidatesStaleEntry`、`testUniqueUncoveredReadFallsBackToUnknown`、`testX87FcmovDeepSlotLowersToPeekSelectWithoutSplit`、`testX87FcmovWindowSlotAndSelfNoop`、`testX87MalformedFcmovIsConservativelySkipped`。

### 5.2 独立复测与指标对比

- **单元测试**：`ninja -C build pcode_to_llvm_test notdec-native-llvm && ./build/bin/pcode_to_llvm_test` 零告警编译通过，退出码 `0`。
- **Coreutils `cksum` + `numfmt` 全优化档（`O0`/`O2`/`O3`/`Os`，共 8 cases，全量 re-lift，run `verify-unknown-wave3-fix`）**：

| Case | 基线 `unknown_calls` (`1b4d63b`) | 修复后 `unknown_calls` | `reads_total`（前 → 后） | `poison` | LLVM 22 `verify` |
|---|---:|---:|---|---:|---|
| `gcc13/O0/cksum` | 2 (`i64`) | **0** | 0 → 0 | 0 | OK |
| `gcc13/O2/numfmt` | 2 (`i80`) | **0** | 5 → 5 | 0 | OK |
| `gcc13/O3/numfmt` | 2 (`i80`) | **0** | 14 → 14 | 0 | OK |
| `gcc13/Os/numfmt` | 3 (`i80`) | **0** | 106 → 106 | 0 | OK |
| 其余 4 档（`O0/numfmt`, `{O2,O3,Os}/cksum`） | 0 | **0** | 无回归 | 0 | OK (4/4) |

- **`fortune` 双架构回归**：
  - `fortune x86_64`：LLVM 22 `verify=OK`，`reads=0`，`unknowns=0`；
  - `fortune i386`：LLVM 22 `verify=OK`，`reads=11`，`unknowns=0`。

### 5.3 真实 IR 语义抽检

- **`O0/cksum` `@FUN_1c445`（`bb_1c4cf`）**：原两次 `%unique_7500_8_in = call i64 @notdec.unknown.i64()` 已完全消除，CRC32 折叠常量 `3903084037`（`0xe8a45605`）与 `3861023505`（`0xe6228b11`）直接传入 `notdec.register.userop.vpinsrq_avx(i128 3903084037, i64 3317288268, i8 1)` 与 `vpinsrq_avx(i128 3861023505, i64 2285074764, i8 1)`，与 `vmovq`+`vpinsrq` 反汇编语义完全一致。
- **`{O2,O3,Os}/numfmt` `@FUN_6024`**：全部 7 处 `fcmovbe st, st(2)` / `st(3)`（`Os` `bb_6753`/`bb_6a43`/`bb_6b06`、`O2` `bb_7e65`/`bb_8432`、`O3` `bb_85a5`/`bb_94af`）不再拆分内部基本块、无 `FCMOV` warning 与 `notdec.unknown.i80`，直接还原为 `fcmp ule/uge` + `@notdec.x87.peek(i8 2/3)` + `select i1 %cond, x86_fp80 %peek, x86_fp80 %neg`，与 `fabsl(x)` 源码语义完全一致。
