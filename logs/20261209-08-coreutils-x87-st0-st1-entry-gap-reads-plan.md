# 20261209-08 Coreutils printf 与 sort 的 x87 ST0/ST1 残留寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：x87 浮点栈寄存器 `ST0` / `ST1` 的 `entry.gap_read`（`load i80, ptr @ST0/@ST1`）
- **受影响范围**：`8` 个 case 共 `15` 条读（`ST1=8`, `ST0=7`），全部集中在 `printf`（O0/O2/O3/Os）与 `sort`（O0/O2/O3/Os）；其中 `O0/sort` 仅剩这 2 条 `ST0/ST1` 读
- **建议分支名**：`fix/x87-st0-st1-gap-reads`

## 1. 问题现象与关键指标

`gcc13/O2/printf` 的 `audit.txt`：
```text
Native register read audit: reads=3 entry=3 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=1 store=3
  units: RSP=1 ST0=1 ST1=1
  vararg consumers:
```

代表性残留读：
- `O2/printf`：`FUN_8e20:%ST0.entry.gap_read`、`FUN_8e20:%ST1.entry.gap_read`
- `O0/sort`：`FUN_74a5:%ST1.entry.gap_read`、`FUN_74a5:%ST0.entry.gap_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/printf/out.ll

# 1. 查看审计与追踪
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_8e20:%ST0.entry.gap_read'

# 2. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0,O2,O3,Os --cases printf \
  --run-id repro-x87-st --jobs 4 --start-stage stack-frame-rewrite
```

## 3. Reviewer 根因分析（阶段 A）

### 3.1 现象核对与真实语义对照

对全部 8 个受影响样本（`gcc13/{O0,O2,O3,Os}/{printf,sort}`，共 15 条 `ST0`/`ST1.entry.gap_read`）进行 `--register-read-audit`、`--register-read-trace`、反汇编与 stage `.ll` 快照排查后，确认全部 8 个 case 共享同一根因——**x87 `ST0` 返回值通道在默认三阶段路径的局部边界阶段（`LocalBoundary`）被整体跳过，导致 `strtold` 及内部 `long double` 返回函数的返回值丢失并退化为入口 `ST0`/`ST1` 寄存器读**：

1. **`O0/sort` `@FUN_74a5`（`general_numcompare`）**：
   - 反汇编 `0x74d6`/`0x74ec` 连续两次调用 `strtold@plt`，每次调用后紧跟 `fstpt -0x30(%rbp)` / `fstpt -0x20(%rbp)` 弹出 `ST0`（`long double` 返回值）并把 `ST1` 移入 `ST0`、`notdec.x87.pop()` 填入 `ST1`。
   - 但在 `001-local-register-ssa-after.ll` 中，两次 `call void @strtold()` 之后**没有任何 `notdec.reg.call_out(@ST0)`**。于是第一次 `fstpt` 读 `@ST0` 直接穿透 `strtold` 读到 `%ST0.entry`，同时窗口搬移把 `%ST1.entry` 写进了 `@ST0`；第二次 `fstpt` 读 `@ST0` 又穿透第二次 `strtold` 读到前一次搬过来的 `%ST1.entry`。最终 IR 变成：
     - `call void @strtold(...)`（`void` 返回，且因缺内置原型被误推为 3 参甚至在 O2/O3/Os 下推成变参 `(i64, i64, ...)`），
     - `store i80 %ST0.entry.gap_read, ptr %notdec_stack.native.ptr4`，
     - `store i80 %ST1.entry.gap_read, ptr %notdec_stack.native.ptr5` —— **真实 `strtold` 返回值被静默替换成入口垃圾读**。
2. **`O0/printf` `@FUN_3799` → `@FUN_30e8` → `@FUN_4625`（`cl_strtold`）→ `@FUN_83dc`（`c_strtold`）→ `@strtold`**：
   - 这是一条 4 层 `long double`（`ST0`）返回链。由于 `LocalBoundary` 既不为 `ST0` 发 `call_out`，也不为内部函数的 `ST0` 发 `exit` 锚点，整条链路全部退化为 `void` 返回，`FUN_4625` 调用 `FUN_83dc` 后 `fstpt` 读到的是前一次 `strtold` 之后窗口搬移进 `ST0` 的 `%ST1.entry.gap_read`。
3. **`O2/O3/Os` `printf`（`FUN_8e20`/`FUN_9ad0`/`FUN_710f`）与 `sort`（`FUN_c880`/`FUN_e680`/`FUN_b15e`）**：
   - 同样全部在调用 `strtold` 后执行 `fstpt` 或直接以 `ST0` 参与 `fcomi`/`fucomi`（如 `O2/sort` `FUN_c880` 直接把两次 `strtold` 的返回值错接成 `%ST0.entry.gap_read` 和 `%ST1.entry.gap_read` 做 `fcmp`）。

### 3.2 精确代码根因

1. **主根因 1：`lib/passes/register/FunctionBuilderSsa.cpp:1743`（`handleLocalCallBoundary`）与 `1852`（`emitLocalExitAnchors`）无条件跳过 `isX87StackRegisterName(unit.Name)`**
   - `RegisterEliminationModel.cpp:876-896` 与 `RegisterSummarySupport.cpp:671-683` 已正确把 `ST0` 加入 `Abi.Outputs` / `Abi.FloatOutputsInOrder` / `Abi.InternalReturnRegisters`（`ST1` 仅作为窗口内部状态不参与 ABI），`!notdec.register.summary` 也已正确算出 `ST0` 的 `MayBeDefinedMask = 0xFFFFFFFFFFFFFFFFFFFF`，Phase 2（`NativeRegisterDemandAnalysis::abiOutputMask`）与 Phase 3（`addConservativeUnknownReturnSlots` / `shapeForInternalFunction` / `bitsOf` / `bitsToSlot`）都已具备完整的 `ST0`（`x86_fp80`）返回槽支持。
   - 但在 Phase 1 的 `LocalBoundary` 模式引入时（`49ba9d55`），`handleLocalCallBoundary`（L1743）和 `emitLocalExitAnchors`（L1852）直接用 `isX87StackRegisterName(unit.Name)` 跳过了全部 `ST0..ST7`，导致 `ST0` 永远不生成 `notdec.reg.call_out` 和 `notdec.reg.exit`。
   - 注：`emitLocalCallEvidence`（L1325/1421/1471/1487）仍应继续跳过全部 `isX87StackRegisterName`，因为 SysV x86/x86-64 ABI 从不通过 x87 栈传递函数参数。

2. **连带根因 2：`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:3255-3259`（`rewriteCallOuts`）与 `3667-3683`（`rewriteBody` 剩余 `call_out`）未按 Phase 2 实际观察位门控 `clobber_read`**
   - 一旦为 `ST0` 开启 `handleLocalCallBoundary`，在带循环的 x87 函数（如 `O2/printf` `FUN_8e20`、`O2/sort` `FUN_c880`）中，循环内不返回 `long double` 的外部调用（`__printf_chk`、`fwrite`、`__errno_location` 等）也会在回边 `fld` 窗口搬移（`ST0 -> ST1 -> notdec.x87.push`）时物化出 `ST0.call_out`。
   - `notdec.x87.push` 并非 `NativeRegisterDemandAnalysis` 的语义观察点（`isAnalyzableCall == false`），因此这些纯窗口搬移 `ST0.call_out` 在 Phase 2 中被观察位为 0（不会把 `__printf_chk` 误推成返回 `ST0`），但由于 `notdec.x87.push` 带副作用不会被 LLVM DCE 删掉，这些 `ST0.call_out` 会存活到 Phase 3。
   - `buildEntryValue`（L1997-2034）已通过 `EntryObserved` 门控 `entry.gap_read`（未被任何语义 sink 观察到的位直接填 0），但 `rewriteCallOuts`（L3255-3259）和 `rewriteBody`（L3667-3683）对未被返回槽覆盖的 `call_out` 位无条件发射 `clobber_read`（`load @ST0`），会导致 `ST0.entry.gap_read` 被转移成大量虚假的 `ST0.clobber_read`（`post_call` 读）。
   - 修复方式：在 Phase 2（`NativeRegisterDemandAnalysis`）记录每个 `call_out` 节点被实际观察到的位掩码 `CallOutObserved`（节点坐标 `[0, BitWidth)`，纯只读数据输出，不增减任何分析阶段），Phase 3 在 `rewriteCallOuts` 与 `rewriteBody` 中仅对 `(uncovered & observed) != 0` 的 `call_out` 落 `clobber_read`，未观察位填 0，与 `EntryObserved` 完全对称。

3. **语义补齐 3：`lib/abi/NativeExternalPrototype.cpp:963` 缺失标准 C99 库函数 `strtold` 原型**
   - `NativeExternalPrototype.cpp` 已收录 `strtol`/`strtoll`/`strtoul`/`strtoull`（L963-966）与 `sqrtl`（`LongDouble`，L927-933），但缺少 `strtold`（`long double strtold(const char *, char **)`）。
   - 即使仅靠根因 1+2 也能为未知外部 `strtold` 自动推断出 `x86_fp80` 返回槽，但在 `O0/sort` 中 `strtold` 会被误推为 3 参 `(i64, i64, i64)`，在 `O2/O3/Os` `sort` 中会被误推为变参 `(i64, i64, ...)` 并带出虚假 `RDX/RCX/R8` 实参。补齐 `strtold` 原型（2 个 `PointerSized` 形参 + `LongDouble` 返回）可让 `printf`/`sort` 中 `strtold` 调用点与源码语义完全一致；同时单测必须独立覆盖**无原型的未知外部函数**与**内部函数链**的 `ST0` 返回，确保核心机制不依赖内置原型表。

### 3.3 架构影响判定

- **不涉及 `Arch2.md` 分析阶段的增减**（纯 Bug 修复，属于 `workflow/Reviewer.md` 阶段 D 情况 1）。

## 4. 修复规划与工单规格（阶段 B）

### 4.1 允许修改的文件白名单

1. `lib/passes/register/FunctionBuilderSsa.cpp`（参考行号：`1737-1750`、`1847-1860`）
2. `include/notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h`（参考行号：`13-17`、`104-116`）
3. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考行号：`3754-3770`、`4118-4126`、`4235-4251`）
4. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（参考行号：`3240-3270`、`3665-3685`）
5. `lib/abi/NativeExternalPrototype.cpp`（参考行号：`960-968`）
6. `tests/native_register_localssa_test.cpp`
7. `tests/native_register_demand_test.cpp`
8. `tests/native_register_interface_test.cpp`

### 4.2 具体改动规格

1. **`FunctionBuilderSsa.cpp`**：
   - `handleLocalCallBoundary`（L1743）：将 `isX87StackRegisterName(unit.Name)` 改为 `isX87StackRegisterName(unit.Name) && Abi.Outputs.count(unit.Name) == 0`。补充简短注释说明 `ST0` 是 SysV x87 浮点返回输出槽，必须生成 `call_out`；`ST1..ST7` 仅为窗口内部状态。
   - `emitLocalExitAnchors`（L1852）：同理将 `isX87StackRegisterName(unit.Name)` 改为 `isX87StackRegisterName(unit.Name) && Abi.Outputs.count(unit.Name) == 0`，使返回 `long double` 的内部函数发射 `notdec.reg.exit(@ST0)`。
   - **护栏**：`emitLocalCallEvidence`（L1325/1421/1471/1487）保持跳过全部 `isX87StackRegisterName`，绝不把 `ST0`/`ST1` 变成调用输入 `call_in` 或函数形参。

2. **`NativeRegisterDemandAnalysis.h` / `NativeRegisterDemandAnalysis.cpp`**：
   - 在 `NativeRegisterDemandSummary` 中新增 `std::map<const llvm::CallInst *, llvm::APInt> CallOutObserved;`（并在 `namespace llvm` 补前向声明 `class CallInst;`）。
   - 在 `DemandAnalyzer` 中新增同名成员，在 `processCallOut`（`wanted` 非零时）记录 `CallOutObserved[node] |= bits.zextOrTrunc(info.BitWidth);`，并在 `run()` 返回前 `summary.CallOutObserved = std::move(CallOutObserved);`。
   - **护栏**：保持 Phase 2 严格纯只读（`IrUnchanged == true`）；不初始化根函数的 `ST0` `LiveOut`（`initializeAbiReturnLive` 仅初始化主整型返回寄存器）。

3. **`NativeRegisterInterfaceRewrite.cpp`**：
   - 新增辅助函数 `callOutObservedMask(const llvm::CallInst *node, unsigned width) const`，从 `Demand.CallOutObserved` 取出节点被观察位（缺失返回全 0）。
   - 在 `rewriteCallOuts`（L3255-3259）：当 `coveredBits.size() < width` 时，计算 `uncovered` 位掩码；仅当 `!(uncovered & callOutObservedMask(node, width)).isZero()` 时才发射 `registerRead(..., ".clobber_read")`，否则 `fallback = nullptr`（未观察位填 0）。
   - 在 `rewriteBody` 剩余 `callOuts` 循环（L3667-3683）：当 `callOutObservedMask(node, info->BitWidth).isZero()` 时用 `ConstantInt::get(node->getType(), 0)` 替换，否则保持发射 `registerRead(..., ".clobber_read")`。
   - **护栏**：已被语义 sink 观察到的 clobber（例如已知 `void` 外部函数 `_ZdlPv` 后读 `RAX` 存全局内存）其 `CallOutObserved != 0`，必须继续保留 `clobber_read`，符合“接口值 > 寄存器读 > unknown”准则，绝不使用 `poison`/`undef`。

4. **`NativeExternalPrototype.cpp`**：
   - 在 `strtol` 附近（L963）新增 `{"strtold", {2, false, false, 1, {ValueType::PointerSized, ValueType::PointerSized}, ValueType::LongDouble}},`。

### 4.3 单元测试规格（正/负例）

1. **`tests/native_register_localssa_test.cpp`**：
   - 正例：调用外部/内部函数后读 `@ST0` 并写 `@ST0` 返回时，`runNativeLocalRegisterSSA` 必须为 `ST0` 生成 `notdec.reg.call_out` 与 `notdec.reg.exit`，同时不生成 `ST0`/`ST1` 的 `notdec.reg.call_in` 或 `ST1` 的 `call_out`/`exit`。
2. **`tests/native_register_demand_test.cpp`**：
   - 正例：外部调用后 `ST0.call_out` 被语义 `store` 观察时，`CallsiteFacts.ExternalReturn["ST0"]` 与 `CallOutObserved[st0CallOut]` 均为全 80 位；
   - 负例：外部调用后 `ST0.call_out` 仅流向 `notdec.x87.push`（非语义观察点）时，`ExternalReturn["ST0"]` 与 `CallOutObserved[st0CallOut]` 均为 0。
3. **`tests/native_register_interface_test.cpp`**：
   - 正例 1（无原型未知外部函数）：调用无内置原型外部函数 `unknown_ld` 后 `fstpt`（`load @ST0` 存栈 + 窗口搬移 `ST1 -> ST0` + `notdec.x87.pop -> ST1`），两次连续调用后：`unknown_ld` 被重建为返回 `x86_fp80`，两次存储拿到两次调用返回值，无 `ST0`/`ST1` 寄存器读；
   - 正例 2（内部 `long double` 返回链）：`caller -> mid -> leaf` 均在 `ST0` 返回，`mid`/`leaf` 重建为返回 `x86_fp80`，不产生 `ST0`/`ST1` 形参或残留寄存器读；
   - 正例 3（未观察 `ST0.call_out` 经 `notdec.x87.push` 不产生 `clobber_read`）：调用不返回 `ST0` 的外部函数后，`ST0` 仅经窗口搬移进入 `notdec.x87.push`，重写后外部函数不获 `ST0` 返回且不生成 `ST0.clobber_read`；
   - 负例（已观察的已知 `void` 外部调用仍保留 `clobber_read`）：继续确保既有 `testKnownVoidExternalDeleteStaysVoid` 语义不受影响，并且对已观察的 clobber 位仍落寄存器读。

### 4.4 拆分工单

单工单 `T1` 覆盖上述 8 个文件的改动与轻量单测验收（增量编译并运行 `native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`、`native_abi_cspec_test`）；随后由 Reviewer 审计 `git diff`，独立构建 `notdec-native-llvm` 并在 `gcc13/{O0,O2,O3,Os}/{printf,sort}`、`fortune`（x86_64/i386）上完成全量指标、LLVM 22 verify 与真实 IR 语义抽检。

## 5. 执行与验收记录（阶段 C）

### 5.1 `dsh` 工单 `T1` 审计摘要

- 工作树：`worktrees/NotDec-bin2llvm2`（分支 `fix/x87-st0-st1-gap-reads`，基底 `a33edc0`）
- 执行结果：`dsh_exit=0`，`final.reason.kind == "completed"`（session `session-9d094f23-9ffb-4b06-96fa-2c5a9dfee2e1`）
- 源码改动（已通读完整 `git diff` 审计，均在白名单内，无不 sound 特判，无 `poison`/`undef`）：
  1. `lib/passes/register/FunctionBuilderSsa.cpp`：`handleLocalCallBoundary` 与 `emitLocalExitAnchors` 改为仅跳过 `isX87StackRegisterName(unit.Name) && Abi.Outputs.count(unit.Name) == 0`，允许 `ST0` 生成 `call_out` 与 `exit` 锚点，保持 `ST1..ST7` 跳过且 `emitLocalCallEvidence` 仍跳过全部 x87 寄存器。
  2. `include/notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h` & `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：新增 `NativeRegisterDemandSummary::CallOutObserved` 并在 `processCallOut` 中按节点坐标累计实际被观察位；同时修复 `ExternalReturn` 与 `CallsiteFacts.ExternalReturn` 在写入 80 位 `ST0` 掩码前未按 `width` 初始化 `APInt` 位宽的问题（防止默认 1 位 `APInt` 截断/断言失败）。
  3. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：新增 `callOutObservedMask()`；`rewriteCallOuts` 仅在 `(uncovered & observed) != 0` 时发射 `clobber_read`，`rewriteBody` 剩余 `call_out` 在观察位为 0 时填 `0`（与 `EntryObserved` 门控一致），已观察的 clobber（如 `_ZdlPv` 后读 `RAX` 存全局内存）继续保留寄存器读。
  4. `lib/abi/NativeExternalPrototype.cpp`：补齐 `strtold` 内置原型（2 个 `PointerSized` 参数、`LongDouble` 返回）。
  5. `tests/native_register_{localssa,demand,interface}_test.cpp`：补齐 `ST0` `call_out`/`exit` 边界测试、`ExternalReturn["ST0"]`/`CallOutObserved` 正负例测试、无原型未知外部函数连续 `fstpt`、内部 `long double` 返回链、未观察 `ST0.call_out` 经 `notdec.x87.push` 不生成 `clobber_read`，以及 `_ZdlPv` 已观察 `RAX.clobber_read` 保留断言。

### 5.2 独立复跑单测

在 `worktrees/NotDec-bin2llvm2` 中统一增量构建并运行：
- `ninja -C build native_register_localssa_test native_register_demand_test native_register_interface_test native_abi_cspec_test notdec-native-llvm`：退出码 `0`
- `./build/bin/native_register_localssa_test`：退出码 `0`
- `./build/bin/native_register_demand_test`：退出码 `0`
- `./build/bin/native_register_interface_test`：退出码 `0`
- `./build/bin/native_abi_cspec_test /sn640/ghidra/Ghidra/Processors/x86/data/languages/x86-64-gcc.cspec`：退出码 `0`

### 5.3 Coreutils `printf`/`sort` 全部 8 个 Case 与 `fortune` 复现验证

所有产物均使用 `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` 与 `opt -passes=verify` 校验通过（退出码 `0`），增量入口为 `snapshots/coreutils/gcc13/<opt>/<case>/stages/000-instcombine-after.bc`（`--start-stage stack-frame-rewrite`）：

| Case | 基线 (`b1dc360`) reads / ST0+ST1 | 修复后 reads / ST0+ST1 | `post_call` | `@strtold` 声明 | LLVM 22 verify |
|---|---:|---:|---:|---|---|
| `gcc13/O0/printf` | 3 (`ST1=1`) | **0 (`ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/O0/sort` | 2 (`ST0=1, ST1=1`) | **0 (`ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/O2/printf` | 3 (`ST0=1, ST1=1`) | **1 (`RSP=1`, `ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/O2/sort` | 56 (`ST0=1, ST1=1`) | **1 (`RSP=1`, `ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/O3/printf` | 3 (`ST0=1, ST1=1`) | **1 (`RSP=1`, `ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/O3/sort` | 52 (`ST0=1, ST1=1`) | **1 (`RSP=1`, `ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/Os/printf` | 63 (`ST0=1, ST1=1`) | **61 (`ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |
| `gcc13/Os/sort` | 50 (`ST0=1, ST1=1`) | **2 (`RSI=1, RSP=1`, `ST0=0, ST1=0`)** | 0 | `x86_fp80 @strtold(i64, i64)` | OK |

- 8 个受影响 case 的 `ST0`/`ST1` 残留读从 **15 条降至 0 条**（`ST0: 7 -> 0`，`ST1: 8 -> 0`），且 0 条新增 `post_call` (`clobber_read`)。
- `fortune` 回归验收：
  - `fortune x86_64`：`reads=0`（verify OK）；
  - `fortune i386`：`reads=11`（`ST0=0, ST1=0`，无回归，verify OK）。

### 5.4 真实 IR 语义抽检

1. **`O0/sort` `@FUN_74a5`（`general_numcompare`）**：两次 `strtold` 调用已恢复为 `%0 = call x86_fp80 @strtold(i64 %RDI.arg, i64 %notdec_stack.native.int17)` 与 `%2 = call x86_fp80 @strtold(i64 %unique_df00_833, i64 %notdec_stack.native.int19)`，并分别直接 `store x86_fp80` 到本地 `long double` 栈槽 `%notdec_stack.native.ptr4` / `ptr5`，供后续 `fcmp ule/uno/ueq` 比较，与反汇编和源码完全一致。
2. **`O0/printf` `@FUN_83dc`（`c_strtold`）→ `@FUN_4625`（`cl_strtold`）**：两者均恢复为 `define internal x86_fp80 @FUN_83dc(i64, i64)` 与 `define internal x86_fp80 @FUN_4625(i64, i64)`；`FUN_4625` 正确接收 `strtold` 与 `FUN_83dc` 的 `x86_fp80` 返回值并以 `ret x86_fp80` 返回给 `FUN_30e8`（注：`FUN_30e8` 的调用者 `FUN_3799` 把 `fstpt` 结果直接经内部变参栈实参传给 `FUN_7ea5`，属变参栈尾参议题，不在本次 x87 读修复范围内）。
3. **`O2/printf` `@FUN_8e20` 与 `O2/sort` `@FUN_c880`**：两次 `strtold` 调用均返回 `x86_fp80`；`FUN_c880` 中第二次 `strtold` 返回值 `%122` 直接与第一次存入栈槽的 `%x87.fp80.value95` 执行 `fcmp ogt/olt/uno/ueq x86_fp80 %122, %x87.fp80.value95`，无任何 `ST0`/`ST1` 入口或调用后残留读。


