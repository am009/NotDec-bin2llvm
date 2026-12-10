# 20261210-06 Coreutils basenc/pr 的 abi_return 终结残留读（待派发）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：终结 sink 为 `abi_return` 的残留读（全 run 共 9 条，全部落在本类 4 个 case），以 `RDX` 为主，值流向 callee 返回槽
- **受影响范围**：`O2/basenc`(总 5 读，`abi_return=2, store=3`；`RDX=5`)、`O3/basenc`(总 7 读，`abi_return=4, control=1, store=4`；`RDX=5,R10=1,R11=1`)、`Os/basenc`(总 6 读，`abi_return=2, store=4`；`RCX=4,RAX=1,RDX=1`)、`Os/pr`(总 11 读，`abi_return=1, store=10`；`RDX=10,RAX=1`)
- **建议分支名**：`fix/basenc-pr-abi-return`
- **派发状态**：已建档待派发（本批 4 路槽位优先给 `20261210-02..05`，按 Dispatcher 补位规则在任一 Reviewer 结束后启动）

## 1. 问题现象与关键指标

`gcc13/O3/basenc` 的 `audit.txt`：

```text
Native register read audit: reads=7 entry=0 range_entry=7 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: abi_return=4 control=1 store=4
  units: R10=1 R11=1 RDX=5
```

代表性残留读：`O2/basenc` 的 RDX 读分布在 `FUN_52c0`(3)、`FUN_37e0`(1)、`FUN_37c0`(1)。本类以 `abi_return` sink 为界（basenc/pr 中终结于 store/control 的同名读一并观察，但立项指标以 abi_return 9 条清零为准）。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O3/basenc/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 从 out.ll 残留读（load @RDX / partial_read @RDX）取 FN:%VAL 后追踪：
"$TOOL" "$OUT" --register-read-audit --register-read-trace '<FUNC>:%<VAL>'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases basenc \
  --run-id repro-abi-return-wave3 --jobs 1 --start-stage stack-frame-rewrite
```

---

## 3. Reviewer 根因分析与修复规划

### 3.1 结论摘要（是否涉及架构变化）

- **结论**：全部 4 个 case 的 9 条 `abi_return` 终结残留读均为 `NativeRegisterDemandAnalysis::initializeAbiReturnLive`（Phase 2 纯只读分析）内的**根函数返回活跃性判定缺口**，属于**纯 Bug 修复**，**不涉及 `Arch2.md` 分析阶段增减**。
- **逐条归类（全部 9 条 `*.entry.gap_read` 与反汇编/快照对照）**：

| 分组 | Case / 函数 | 残留读 | 真实源码/汇编语义 | 根因（`NativeRegisterDemandAnalysis.cpp`） |
|---|---|---|---|---|
| **组 1**（5 条） | `O2/basenc`: `FUN_37e0`, `FUN_37c0`<br>`O3/basenc`: `FUN_3810`, `FUN_37f0`<br>`Os/basenc`: `FUN_33af` | `RDX[8:24]` (`entry.gap_read`) | `isbase16` / `isbase32hex`（取地址根函数，返回 `bool`）。汇编为 `lea -0x30(%rdi),%eax; setbe %al; ...; setbe %dl; or %edx,%eax; ret`。`setbe %dl` 仅写 `RDX[0:8]`，未初始化高位 `RDX[8:32]` 被 `or %edx,%eax` 带入 `RAX[8:32]`。`RDX` 摘要：`MayUseEntry=0xFFFFFF00`、`MayBeEntry=0xFFFFFFFFFFFFFF00`、`MayBeDefined=0xFF`。 | 判据 C（`L1819-1837`）仅检查根函数自身的 `RAX.entry`（要求 `RAX.RawMayUseEntry & [8:32) != 0` 且仅匹配 `boundary->Global == global`），未覆盖其他寄存器（如 `RDX`）的“低字节本地定值、高位未初始化入口”污染 `RAX[8:32]`。 |
| **组 2**（2 条） | `O3/basenc`: `FUN_57c0`（根调用者 `FUN_66b0`/`FUN_5df0`）、`FUN_5e20`（根调用者 `FUN_6590`/`FUN_6250`） | `R10[8:24]`、`R11[8:24]` (`entry.gap_read`) | `base*_decode_ctx`（返回 `bool`）。`FUN_57c0` 内 `setcc %r10b; mov %r10d,%eax`，`FUN_5e20` 内 `setne %r11b; and %r11d,%r8d; mov %r8d,%eax`，均将非 ABI 输入寄存器 `R10`/`R11` 的未初始化入口 `[8:32)` 带入 `RAX[8:32]`，且 `RAX[0:8]` 完全本地定值；根包装函数 `FUN_66b0`/`FUN_5df0`/`FUN_6590`/`FUN_6250` 直接返回 callee 的 `RAX`（无 `movzbl`）。注：`FUN_5e20` 中 `R11[8:24]` 同时显示 `store`/`control` sink 是因为 `%4 = and i32` 存活导致无掩码 provenance 沿 `%4 -> trunc i8` 误报，收窄 `RAX` 到 `i8` 后该读彻底变死消除。 | 判据 C 既不支持非 `RAX` 寄存器，也不跨内部 callee `call_out(@RAX)` 向下追溯。此外 `FUN_5e20` 反向切片达 ~249 节点，逼近原 `budget=256`。 |
| **组 3**（1 条） | `Os/basenc`: `FUN_371d`（及调用者 `FUN_43e6`） | `RAX[0:64]` (`entry.gap_read`) | `void base32_encode` / `void base32hex_encode`（取地址根函数）。早退路径（`inlen==0`/`outlen==0`）从未写 `RAX`（`MayBeEntry=0xFFFFFFFFFFFFFFFF`）；循环体 `mov (%rdi),%al; mov %eax,%ecx; shr $3,%cl; and $0x1f,%ecx` 在 Phase 1 留下死高位读 `RAX.RawMayUseEntry=0xFFFFFF00`（低字节 `[0:8)` 为 0）。 | `initializeAbiReturnLive` `L1759` 检查 `rawUse.isZero()` 过严：高位死读使 `rawUse != 0`，导致 `(mayEntry & lowByte) == lowByte` 的真 void 根函数漏判，仍注入 64 位 `LiveOut[RAX]`。 |
| **组 4**（1 条） | `Os/pr`: `FUN_3814`（根调用者 `FUN_6d82`） | `RAX[8:56]` (`entry.gap_read`) | `FUN_6d82`（`static bool print_stored`，取地址根函数）调用 `FUN_3814`（`void print_white_space`，`RAX`: `MayUseEntry=0`, `MayBeEntry=0xFFFFFFFFFFFFFFFF`, `MayBeDefined=0xFFFFFFFFFFFFFFFF`），随后直接 `mov $0x1,%al; ret`（`EXIT RAX[0:8] = i8 1`，`EXIT RAX[8:32]` 与 `EXIT RAX[32:64]` 经 PHI 到达 `FUN_3814` 的 `call_out(@RAX)`）。因 `FUN_6d82` 自身在前面改写过 `RAX`，其 `MayBeEntry=0`。 | 现有判据 A/B/C 均未识别“根函数 `EXIT RAX[8:32)` 到达已证 void callee 的 `call_out(@RAX)` clobber，而 `EXIT RAX[0:8]` 完全不依赖该 void clobber 或 `RAX.entry`”。收窄 `FUN_6d82` 到 `i8` 后 `FUN_3814` 的 `LiveOut[RAX]` 归零变为 `void`，残留读清零。 |

### 3.2 精确修复方案与 Soundness 护栏

**允许修改的文件白名单**：
1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（主要参考行号段：`L1726-1851`、`L2692-3145`）
2. `tests/native_register_demand_test.cpp`（末尾新增正/负例单测并在 `main()` 注册）

禁止修改其他任何源码、脚本或配置文件。

**三处正交改动规格**：

1. **改动 1（Void 根函数与判据 A 放宽为低字节 `rawUse` 判空，`L1759-1775`）**：
   - 仍在 `!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 && !isNativeVarArgFunction(function)` 保护内：
   - 将 `L1759` 的 `if (rawUse.isZero() && width >= 8)` 改为检查 `(rawUse & lowByte).isZero()`（且 `(mayEntry & lowByte) == lowByte` 时直接 `return` 跳过 ABI 返回活跃性）；
   - 同步将 `L1768`（判据 A）的 `rawUse.isZero()` 对齐为 `(rawUse & lowByte).isZero()`（与判据 C 一致）。
   - **Soundness 护栏**：若 `RAX` 低字节 `[0:8)` 曾作为入口被读（`(rawUse & lowByte) != 0`），绝不跳过或收窄。

2. **改动 2（泛化判据 C：支持任意具有未初始化高位入口的寄存器，并有界穿透内部 callee `call_out(@RAX)`，`L1819-1837` & `L2692-3145`）**：
   - 新增辅助判据 `isUninitializedUpperEntryRegister(owner, reg, primary)`：
     - 要求 `reg` 非 `Ignored` 且非 segment base、`width >= 32`、存在 `SummaryRegisterFact`；
     - 要求 `(rawUse & lowByte).isZero()`、`!(rawUse & upperTo32).isZero()`、`(mayEntry & lowByte).isZero()`；
     - **ABI 输入寄存器额外护栏**：若 `reg != primary && Abi.Inputs.count(unitName) != 0`（如 `RDX`/`RCX`/`RSI`/`RDI`/`R8`/`R9`），额外要求 `!(mayEntry & upperTo32).isZero()`，确保该寄存器的 `[8:32)` 确实是低字节局部写（如 `setcc dl`）残留的未修改入口，拒绝 `uint32_t f(a,b,c){ return (c & ~0xff) | (a < 10); }` 这类改写或保留全宽 ABI 参数的真 32 位函数。
   - 新增 `collectExitUpperUninitializedEntries(function, primary)`（严格位保留/重组反向遍历，支持 `Trunc`/`ZExt`/`SExt`/`PHI`/`Select`/`And`/`Or`/`Xor`/`Shl`/`LShr`/`AShr`；遇到内部 callee 的 `call_out(@primary)` 按 `callee.MayBeDefined` 拆分为 `passthroughBits` 回溯 `boundary->Value` 与 `definedBits` 递归进入 callee `ExitNodes`，深度上限 `<= 6`，单次 worklist `budget = 1024`），收集所有被出口 `[8:32)` 严格触及且满足 `isUninitializedUpperEntryRegister` 的 `(witnessFn, witnessReg)`。
   - 对每个 witness `(witnessFn, witnessReg)`，先确认 `witnessFn` 对 `primary` 满足 `(mayEntry_primary & lowByte).isZero()`，再执行保守低字节独立性验证 `exitLowByteMayReachWitnessEntry(function, primary, witnessFn, witnessReg)`（位运算按精确掩码、非位运算传播全掩码、内部 `call_out(@primary)` 按 `callee.MayBeDefined` 拆分并递归、`depth <= 6`、`budget = 1024`；预算耗尽、深度超限或遇到调用环一律保守返回 `true`）。若返回 `false`（即根函数出口 `[0:8)` 与 `(witnessFn, witnessReg)` 入口位级无关），则置 `narrowHighBits = true`。
   - 调用点（`L1819-1837`）：对根函数 `function` 自身 `primary` 仅要求 `(mayEntry & lowByte).isZero() && (rawUse & lowByte).isZero()`（不再要求根函数自身 `RAX` 有 `rawUse & upperTo32 != 0`，原自污染场景作为 `witnessFn == &function && witnessReg == global` 的特例被完整涵盖）。

3. **改动 3（Void callee 的 `RAX` clobber 污染根函数 `EXIT RAX[8:32)` 时收窄到 `i8`）**：
   - 新增 `isProvenVoidReturnCallee(callee, primary)`：
     - `callee == nullptr` 返回 `false`（间接调用保守排除）；
     - 外部声明：仅当 `Prototypes != nullptr` 且查到原型满足 `MaxReturnRegisters == 0 || NoReturn` 返回 `true`；
     - 内部 callee：要求 `width >= 32` 且 `(callee.MayBeDefined & upperTo32) != 0`（确有可能 clobber `[8:32)`，未改写则走透传而非 clobber），且满足以下任一 void 证据：
       1. `(rawUse & lowByte).isZero() && (mayEntry & lowByte) == lowByte`；
       2. `exitRegisterHasOnlyVoidOrEntrySources(*callee, primary, ...)`；
       3. `exitRegisterHasAnyKnownVoidClobberPath(*callee, primary, ...)`。
   - 新增 `exitUpperBitsReachVoidCalleeClobberWithoutLowByte(function, primary)`（在 `!narrowHighBits && width >= 32` 且根函数自身 `(mayEntry & lowByte).isZero()` 时调用）：
     - 严格方向从根函数 `EXIT primary[8:32)` 反向传播（`budget = 1024`，内部非 void callee 穿透 `depth <= 6`），检查是否触及满足 `isProvenVoidReturnCallee` 的 `call_out(@primary)`；
     - 保守方向从根函数 `EXIT primary[0:8)` 反向传播（`budget = 1024`，`depth <= 6`，超预算/超深度/环一律保守返回 `true`），确认低 8 位不依赖任何 `isProvenVoidReturnCallee` 的 `call_out(@primary)` 也不依赖 `primary.entry`。
     - 两侧均通过则置 `narrowHighBits = true`。

### 3.3 待补正/负例单元测试规格（`tests/native_register_demand_test.cpp`）

1. `testVoidRootWithUpperOnlyRawUseSkipsAbiReturnLive`（正例：改动 1，对应 `Os/basenc FUN_371d`）
2. `testRootWithLowByteRawUseAndEntryPathKeepsAbiReturnLive`（负例：改动 1，低字节有 `rawUse` 时保留 64 位）
3. `testRootBoolReturnWithAbiInputUpperEntryOrShapeNarrowsToI8`（正例：改动 2，`isbase16` 的 `RDX` 形状）
4. `testRootBoolReturnViaCalleeScratchUpperEntryNarrowsToI8`（正例：改动 2，`FUN_66b0 -> FUN_57c0` 的 callee `R10` 形状）
5. `testRootWithOverwrittenAbiInputUpperBitsKeepsFullLiveOut`（负例：改动 2，`RDX` 全写 `MayBeEntry=0` 拒绝收窄）
6. `testRootShiftingCalleeUpperEntryIntoLowByteKeepsFullLiveOut`（负例：改动 2，`return callee() >> 8` 拒绝收窄）
7. `testRootBoolReturnWithVoidInternalCalleeUpperClobberNarrowsToI8`（正例：改动 3，`FUN_6d82 -> FUN_3814` 形状）
8. `testRootReturnWithNonVoidCalleeUpperBitsKeepsFullLiveOut`（负例：改动 3，非 void callee 不收窄）

### 3.4 工单拆分

- **单工单 T1**（目标文件正交且紧耦合，统一由单个全新 `dsh` 会话完成）：实现上述 3 处改动与 8 个单测，仅增量编跑 `native_register_demand_test` + `native_register_interface_test` 验证通过；随后由 Reviewer 审计 diff、构建 `notdec-native-llvm` 并在 4 个 Bench case 上复跑增量 lifting + `--register-read-audit` + LLVM 22 `llvm-as`/`opt -passes=verify` + IR 语义抽检。

---

## 4. 实施记录与最终验收结果

### 4.1 改动摘要（由 `dsh` 工单 T1/T2 实施，Reviewer 全量 diff 审计通过）

- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：
  1. **Void 根函数与判据 A**：在 `!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 && !isNativeVarArgFunction(function)` 内将 `rawUse.isZero()` 放宽为 `(rawUse & lowByte).isZero()`；判据 A 同步增加 `!exitLowByteMayReachWitnessEntry(function, global, &function, global)` 保守护栏，防止 `add`/移位把高位入口带入低字节时误收窄。
  2. **泛化判据 C**：新增 `isUninitializedUpperEntryRegister`（对 ABI 输入寄存器额外要求 `!(mayEntry & upperTo32).isZero()`）与 `exitUpperBitsReachUninitializedEntryWithoutLowByte` + `exitLowByteMayReachWitnessEntry`，复用统一反向位传播引擎 `traverseExitValueBits`（`budget = 1024`，内部 `call_out(@primary)` 按 `MayBeDefinedMask` 拆分为 `passthroughBits`/`definedBits` 且深度 ≤6，调用栈防环，保守方向超限/遇环返回 `true`）；清理已被替代的 3 个旧私有助手（`valueBitsMayReachSelfEntry` / `valueBitsStrictlyReachSelfEntryUpper` / `exitUpperBitsReachSelfEntryWithoutLowByte`）。
  3. **判据 D（Void callee clobber）**：新增 `isProvenVoidReturnCallee` 与 `exitUpperBitsReachVoidCalleeClobberWithoutLowByte`，当根函数 `EXIT RAX[8:32)` 严格触及已证 void callee 的 `call_out(@RAX)` clobber、且 `EXIT RAX[0:8]` 保守验证不依赖该类 clobber 或 `RAX.entry` 时收窄 `LiveOut[RAX]` 到 `i8`。
- `tests/native_register_demand_test.cpp`：新增全部 8 个正/负例单元测试（覆盖改动 1–3 及 callee 侧 `LiveOut`/`EntryDemanded` 断言），均在 `main()` 注册通过。

### 4.2 单元测试与回归验收

- `ninja -C build native_register_demand_test native_register_interface_test notdec-native-llvm`：退出码 `0`
- `./build/bin/native_register_demand_test`：退出码 `0`（全部通过）
- `./build/bin/native_register_interface_test`：退出码 `0`（全部通过）
- `fortune` x86_64：`reads=0`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过
- `fortune` i386：`reads=11`（无回归），LLVM 22 `llvm-as` + `opt -passes=verify` 通过

### 4.3 目标 4 Cases 前后指标对比（从 `001-stack-frame-rewrite-after.bc` 跑 `--start-stage local-register-ssa`）

| Case | 修复前 `reads` | 修复后 `reads` | 修复前 `abi_return` | 修复后 `abi_return` | 修复前 `sinks` / `units` | 修复后 `sinks` / `units` | LLVM 22 verify |
|---|---:|---:|---:|---:|---|---|---|
| `gcc13/O2/basenc` | 5 | **3** | 2 | **0** | `abi_return=2 store=3` / `RDX=5` | `store=3` / `RDX=3` | OK |
| `gcc13/O3/basenc` | 7 | **3** | 4 | **0** | `abi_return=4 control=1 store=4` / `R10=1 R11=1 RDX=5` | `store=3` / `RDX=3` | OK |
| `gcc13/Os/basenc` | 6 | **4** | 2 | **0** | `abi_return=2 store=4` / `RAX=1 RCX=4 RDX=1` | `store=4` / `RCX=4` | OK |
| `gcc13/Os/pr` | 11 | **10** | 1 | **0** | `abi_return=1 store=10` / `RAX=1 RDX=10` | `store=10` / `RDX=10` | OK |
| **合计** | **29** | **20** | **9** | **0** | — | — | **4/4 OK** |

### 4.4 真实 IR 语义抽检结论

- `O2/basenc` (`FUN_37e0`, `FUN_37c0`)、`O3/basenc` (`FUN_3810`, `FUN_37f0`)、`Os/basenc` (`FUN_33af`)：全部还原为 `define internal i8 @FUN_xxxx(i8 %RDI.arg)`，函数体为 `((ch - 48) < 10) || ((ch - 65) < 6|22)`，与原始 C 源码 `isbase16`/`isbase32hex` 逐行等价，无任何寄存器读。
- `O3/basenc` (`FUN_57c0` / `FUN_66b0` / `FUN_5df0` 与 `FUN_5e20` / `FUN_6590` / `FUN_6250`)：全部收窄为返回 `i8`（`bool base*_decode_ctx`），`R10`/`R11` 残留读与连带伪 `store`/`control` sink 彻底消除。
- `Os/basenc` (`FUN_371d` / `FUN_43e6`)：均正确还原为 `void` 返回（`base32_encode` / `base32hex_encode`），`RAX` 残留读清零。
- `Os/pr` (`FUN_6d82` / `FUN_3814`)：`FUN_6d82`（`bool print_stored`）正确收窄为 `define internal i8 @FUN_6d82(i64 %RDI.arg)` 并 `ret i8 1`，其调用的 `FUN_3814`（`void print_white_space`）收口为 `define internal void @FUN_3814()`，`RAX` 残留读清零。

**状态**：纯 Bug 修复，不涉及 `Arch2.md` 分析阶段增减，按 `workflow/Reviewer.md` 阶段 D 情况 1 执行 `rebase main` + `MERGE-LOCK` 线性 fast-forward 合流并释放 worktree。
