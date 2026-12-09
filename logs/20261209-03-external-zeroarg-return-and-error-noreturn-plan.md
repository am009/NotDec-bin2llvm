# 20261209-03 零参已知外部原型返回槽修复与 `error(const_nonzero)` 条件 Noreturn 截断计划

## 0. 用户原始 Prompt

> 对，容易修复的启动修复一下吧，如果是语义难以静态分析推理出来的还是先放一放。修复bug的可以直接合并，但是如果是涉及Arch2.md里面那种分析架构和步骤的增减的必须要先讨论。
>
> 只需要分析问题并规划，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。开始每次修复都创建新的单独的log文件。每个任务都最好创建独立的session而不能始终共享session。另外，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。

---

## 1. 现状与根因定位（纯 Bug 修复，不改 Arch2 架构与阶段）

基于 GCC 13 coreutils `smoke-14` 基线（`20261209-baseline-gcc13-smoke14-a80f8ee`）对 `Os/dd`、`O2/md5sum`、`O3/ls` 的实测 IR 追踪，定位出两处明确的语义 bug，改动均局限在既有寄存器消除路径内：

### 1.1 Bug A — 零参已知外部原型（无显式 `TypedReturn`）返回值被静默丢弃为 `void`

- **实证**：`Os/dd` `main` 中 `call void @getpagesize()` 紧跟 `%RAX.clobber_read5572/5573` 拼装成 `i32` 再 `sext` 写入全局 `page_size`；快照 `002-local-register-ssa-after.bc` 中 `%RAX.call_out` 正常被观察，但经 `003-register-interface-rewrite-after.bc` 后 `@getpagesize` 仍为 `declare void @getpagesize()`。
- **代码根因**：
  1. `lib/abi/NativeExternalPrototype.cpp` 中共有 26 个 0 参且未写显式 `TypedReturn` 的库函数原型（`{0, false}`，默认 `MaxReturnRegisters = 1`），涵盖 `getpagesize`、`getuid`、`geteuid`、`getgid`、`getegid`、`getppid`、`getpgrp`、`gnu_get_libc_version`、`rand`、`pthread_self`、`dlerror`、`ERR_get_error`、`ERR_peek_last_error`、`arc4random`、`setsid`、`sched_getcpu` 等；
  2. `NativeRegisterInterfaceRewrite::gatherExternalShapes()`（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:1021`）对 `shape.Params.empty() && shape.Returns.empty()` 的原型跳过写入 `ExternalShapes`；
  3. 随后的 `inferUnknownExternalShapes()`（`NativeRegisterInterfaceRewrite.cpp:1314-1323`）：
     ```cpp
     if (!observedExternalReturns(calls).empty()) {
       if (existing == ExternalShapes.end() && !hasKnownPrototype &&
           InferredExternalDeclShapes.count(callee->getName().str()) != 0) {
         existing = ExternalShapes.emplace(callee, SignatureShape{}).first;
       }
       if (existing != ExternalShapes.end()) {
         appendObservedExternalReturns(*callee, calls, existing->second);
       }
     }
     ```
     因 `hasKnownPrototype == true`，`existing` 始终为 `ExternalShapes.end()`，`appendObservedExternalReturns()` **永不被调用**，导致全部 26 个 0 参非 void 外部函数的返回值被静默丢弃并退化为 `%RAX.clobber_read`！

### 1.2 Bug B — glibc/gnulib `error(const_nonzero, ...)` 与 `error_at_line(const_nonzero, ...)` 未做条件 `noreturn` 截断

- **实证**：`O2/md5sum` `main` 行 954 `call void (i64, i64, i64, ...) @error(i64 1, i64 0, ...)`、`Os/dd` `main`、`O3/ls` `main` 在 `status == 1` 调用后均产生伪 fallthrough 控制流边，落入无关基本块并派生大量 `RCX/RDX/R8/R9/RDI/RSI/ZMM1-4.clobber_read`。
- **代码根因**：glibc/gnulib 的标准 ABI 明确规定 `error(int status, ...)` 与 `error_at_line(int status, ...)` 在 `status != 0` 时必然调用 `exit(status)` 永不返回；GCC 据此省略返回后路径的寄存器保持。当前 `truncateKnownNoReturnCalls()`（`lib/passes/register/RegisterEliminationModel.cpp:223-259`）仅检查无条件 `NoReturn` 原型，未识别“已知条件 noreturn 函数 + 第一整型实参为编译期非零常量”的调用点。

---

## 2. 精确修改规格与 Soundness 护栏

- **Worktree / 分支**：副 worktree `/sn640/NotDec-bin2llvm2`（`dev`，开工前 `reset --hard main`）
- **允许修改文件（严格边界，与主 worktree 零交集）**：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
  - `lib/passes/register/RegisterEliminationModel.cpp`
  - `tests/native_register_interface_test.cpp`
  - `tests/native_register_localssa_test.cpp`
- **参考行号**：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:1008-1030`（`gatherExternalShapes`）与 `1245-1325`（`appendObservedExternalReturns` / `inferUnknownExternalShapes`）
  - `lib/passes/register/RegisterEliminationModel.cpp:205-260`（`isKnownNoReturnCall` / `truncateKnownNoReturnCalls`）
  - `lib/passes/register/NativeLocalRegisterSSA.cpp:535-558`（`truncateKnownNoReturnCalls` 调用处，只读参考）
  - `tests/native_register_interface_test.cpp` 末尾与 `tests/native_register_localssa_test.cpp` 末尾

### 2.1 修复 A：`NativeRegisterInterfaceRewrite.cpp:1314-1323`
在 `inferUnknownExternalShapes()` 中，当 `!observedExternalReturns(calls).empty()` 且 `existing == ExternalShapes.end()` 时：
- 若 `!hasKnownPrototype`：沿用现有逻辑（需 `InferredExternalDeclShapes.count(...) != 0`）；
- 若 `hasKnownPrototype`：查找 `const NativeExternalPrototype *prototype = lookupNativeExternalPrototype(Prototypes, callee->getName());`；当 `prototype != nullptr && !prototype->NoReturn && prototype->MaxReturnRegisters > 0 && !prototype->TypedReturn && prototype->ReturnSlots.empty()` 时，先临时构造 `SignatureShape shape`，调 `appendObservedExternalReturns(*callee, calls, shape)`，仅当 `!shape.Returns.empty()` 时将其插入 `ExternalShapes`（绝不产生空 shape，也绝不突破 `MaxReturnRegisters == 0` / `NoReturn` 的 void 护栏）。

### 2.2 修复 B：`RegisterEliminationModel.cpp:223-259` 条件 `noreturn` 截断
在 `RegisterEliminationModel.cpp` 匿名命名空间新增精准辅助函数：
1. `isConditionalNonZeroStatusNoReturnCallee(const llvm::Function &callee)`：
   - 仅当 `callee.isDeclaration()`，且规整化符号名（复用 `lib/abi/NativeExternalPrototype.cpp` 同口径：去掉前导 `_`/`@plt` 或版本号后缀，或者直接比对 `callee.getName()` 及去 `@plt`/`.` 版本前缀后）精确等于 `"error"` 或 `"error_at_line"` 时返回 `true`。
2. `hasProvablyNonZeroFirstIntArg(const llvm::CallInst &call)`：
   - 检查调用函数所在的 `Module`：优先仅在 ABI 的第一个整型输入寄存器明确为 `@RDI`（即模块含 `!notdec.abi` 且为 x86_64 SysV，或直接查模块 `AbiFacts::IntegerInputsInOrder` 首槽为 `"RDI"`，避免在 i386 cdecl 栈传参 ABI 上误判寄存器）；
   - 在 `call.getParent()` 内从 `call.getPrevNode()` 反向扫描：
     - 若遇到普通非 helper `CallBase`（既非 intrinsic、也非 `notdec.partial_read.*`/`notdec.partial_write.*`/`notdec.register.native_frame.keep`）：停止并返回 `false`（寄存器被 clobber）；
     - 若遇到写入 `@RDI` 的 `StoreInst`：检查其值是否为 `llvm::ConstantInt`，若是则判断 `static_cast<int32_t>(ci->getZExtValue()) != 0`（因 `status` 为 C `int` 32 位），非零返回 `true`，为零返回 `false`；非 `ConstantInt` 立即返回 `false`；
     - 若遇到 `@notdec.partial_write.*` 写入 `@RDI`：
       - 若 `offset == 0 && width == 32`（即写 `EDI`，如 `mov $1, %edi` / `xor %edi, %edi`）：若值为 `ConstantInt`，非零返回 `true`，为零返回 `false`；非 `ConstantInt` 返回 `false`；
       - 若与 `[0, 32)` 有任意其他重叠部分写：保守返回 `false`；
       - 若 `offset >= 32`（仅写高 32 位）：忽略并继续向前找低 32 位写。
     - 扫描到块首仍未找到写：返回 `false`（不跨块猜测，100% sound）。
3. 在 `truncateKnownNoReturnCalls()` 循环中：
   - 除现有 `isKnownNoReturnCall(*callee, prototypes, facts, extraNoReturn)` 外，当 `isConditionalNonZeroStatusNoReturnCallee(*callee) && hasProvablyNonZeroFirstIntArg(*call)` 时同样将 `{call->getNextNode(), &function}` 加入 `work` 列表，走统一的 `changeToUnreachable` + `removeUnreachableBlocks` 截断。

### 2.3 新增单元测试
1. **`tests/native_register_interface_test.cpp`**（针对 Bug A）：
   - 正例：调用内置 0 参已知原型 `@getpagesize()`（`FixedArgs=0`, `MaxReturnRegisters=1`, 无 `TypedReturn`），调用后 `call_out(@RAX)` 低 32 位被观察并写入内存 → 重写后声明变为 `i64 @getpagesize()`，调用点接收返回值，**0 条** `%RAX.clobber_read`；
   - 负例：调用 0 参且显式 `MaxReturnRegisters=0`（void）的外部原型，即使调用后存在 `RAX` 读也不得补出返回值。
2. **`tests/native_register_localssa_test.cpp`**（针对 Bug B）：
   - 正例 1：`store i64 1, ptr @RDI` 后 `call void @error()`，紧跟后续分支与基本块 → 调用后被截断为 `unreachable`，不可达后继块被删除；
   - 正例 2：`notdec.partial_write.i64.i32(ptr @RDI, i32 2, i64 0)` 后 `call void @error_at_line()` → 调用后被截断为 `unreachable`；
   - 负例 1：`store i64 0, ptr @RDI`（`status == 0`）后 `call void @error()` → **不得截断**，后续代码完整保留；
   - 负例 2：动态非静态常量写入 `@RDI`（如从内存 `load`）后 `call void @error()` → **不得截断**；
   - 负例 3：`store i64 1, ptr @RDI` 与 `call void @error()` 之间隔着另一条普通函数调用 `call void @helper()` → **不得截断**。

---

## 3. 分级验收标准

1. **工单轻量验收（副 worktree dsh 内）**：
   - `ninja -C build native_register_interface_test native_register_localssa_test` 退出 0；
   - 分别运行 `./build/bin/native_register_interface_test` 与 `./build/bin/native_register_localssa_test` 全绿退出 0；
   - 严禁在工单内重链 `notdec-native-llvm` 或跑全量 `ctest`。
2. **编排者合流后里程碑验收**：
   - 重建 `notdec-native-llvm`，验证 `Os/dd` `main` 中 `@getpagesize` 恢复为有返回值调用且 `%RAX.clobber_read` 归零；
   - 验证 `O2/md5sum`、`Os/dd`、`O3/ls` 中 `error(1, ...)` 调用后伪 fallthrough 与对应 `clobber_read` 消除，而 `error(0, ...)` 保留不变；
   - 全量 `smoke-14`（56 例）及 `fortune` x86_64/i386 回归 `verify` 全绿。

---

## 4. 执行与实测记录

### 4.1 提交记录
- **`aff7c52`**（副 worktree `/sn640/NotDec-bin2llvm2` 并行实施，独立 `dsh` 会话 `/tmp/dsh-20261209-03.jsonl`，`exit=0`，`completed`，`rebase main` + `merge --ff-only` 线性合流）：
  - 修改 `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（修复 0 参非 void 已知外部原型漏调 `appendObservedExternalReturns`）、`lib/passes/register/RegisterEliminationModel.cpp`（`error`/`error_at_line` 常量非零 `status` 条件 `noreturn` 截断）、`tests/native_register_interface_test.cpp`（2 组正负例单测）、`tests/native_register_localssa_test.cpp`（5 组正负例单测）。
- **`b1dc360`**（副 worktree 独立聚焦跟进会话 `T2b`，`/tmp/dsh-20261209-03-t2b.jsonl`，`exit=0`，`completed`，`merge --ff-only` 线性合流）：
  - 首轮 `smoke-14` 验收中审计 `O2/sort` 唯一 `+3` 异常（`56→59`），定位出既有隐藏 bug：`RegisterSummaryCore.cpp:263` 仅凭 `out.EndsInNoReturn` 收集 `noreturn` 出口的 `MayUseEntry` 与 `NoReturn`，漏掉了因 `error(const_nonzero)` / callsite hint 截断成 `unreachable` 的可达块，导致 `badfieldspec`（`FUN_c690`）与 `sort_die`（`FUN_e9f0`）丢失全部形参并退化为 `%RDI.entry.gap_read`/`%RSI.entry.gap_read`；
  - 修改 `lib/passes/register/RegisterSummaryCore.cpp`（将 `out.Reachable && isa<UnreachableInst>(block.getTerminator())` 纳入 noreturn 出口）并在 `tests/native_register_summary_test.cpp` 新增回归单测。

### 4.2 联合回归与里程碑验收（`b1dc360`）
- **单元测试**：`native_register_interface_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_summary_test`、`native_stack_pad_slot_test` 全部通过。
- **`fortune` 双架构回归**：`x86_64` verify OK / `reads=0`；`i386` verify OK / `reads=11`（无回退）。
- **Coreutils `smoke-14` 对比（56 例，`--start-stage stack-frame-rewrite`，总耗时 7.41 s，产物 `/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/`）**：

| Opt | Cases | Verify | Unknown / Poison | 基线 Reads (`a80f8ee`) | 波次 1 Reads (`b1dc360`) | 净变化 |
|---|---:|---|---:|---:|---:|---:|
| O0 | 14 | 14/14 | 0 / 0 | 13 | **6** | **-7 (-53.8%)** |
| O2 | 14 | 14/14 | 0 / 0 | 109 | **89** | **-20 (-18.3%)** |
| O3 | 14 | 14/14 | 0 / 0 | 109 | **84** | **-25 (-22.9%)** |
| Os | 14 | 14/14 | 0 / 0 | 297 | **255** | **-42 (-14.1%)** |
| **合计** | **56** | **56/56** | **0 / 0** | **528** | **434** | **-94 (-17.8%)** |

- **全集无回退**：21 个 case 改善、**0 个 case 上升**；边界读 `100 → 26`（**-74%**），`abi_return` sink `4 → 0`。
- **真实 IR 语义核对**：
  - `Os/dd` `main`：`%28 = call i64 @getpagesize()` + `shl/ashr 32` 写入全局 `page_size`，`%RAX.clobber_read` 归零；
  - `O2/md5sum` `main`：`error(1, ...)` 精准截断为 `unreachable`，`error(0, ...)` 完整保留后续分支，整文件残留读 `10 → 1`（仅剩 `version_etc` 的 `RSP.entry`）；
  - `O2/sort` `FUN_c690`（`badfieldspec`）：恢复为 `define internal void @FUN_c690(i64 %RDI.arg, i64 %RSI.arg) #3 ... !notdec.register.summary.noreturn`，0 条 `gap_read`。

