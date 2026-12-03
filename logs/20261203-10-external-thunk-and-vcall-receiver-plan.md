# 20261203-10 纯外部 thunk 转发与两级虚调用基址实参证据修复计划

## 0. 用户原始 Prompt

> 当前IR中还存在一些问题，阅读logs/20261203-08-hexx64-missing-call-arguments.md，讨论一下有什么可以快速修复的点。但是对虚函数表的解析，和C++异常的解析，这种复杂的就先算了。先讨论方案，先不直接改进
>
> 可以直接做那个A2通用修复吧。如果还需要加hint也可以加。B这个按照你推荐的来
>
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。开始每次修复都创建新的单独的log文件。每个任务都最好创建独立的session而不能始终共享session。另外，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。

---

## 1. 问题根因总结

基于 `logs/20261203-08-hexx64-missing-call-arguments.md`、`/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` 与 `/tmp/m7-hexx-hints-v3.ll` 的实测定位，两类缺参均可不依赖虚表解析或 C++ 异常解析，在 Phase 1（`local-register-ssa`）内通用修复：

1. **纯外部 thunk 直接调用缺参（`FUN_29a660` 412 处调用丢 size、`FUN_166a20` 1 处调用丢实参）**：
   - 快照中 `FUN_29a660` 为 `define internal void @FUN_29a660() { entry: tail call void @qalloc_or_throw(); ret void }`，无地址取用、不在 `notdec.preserved.functions`。
   - 因未知外部 `qalloc_or_throw` 在 `NativeRegisterSummary` 中按 `NoInputs` 建模，`FUN_29a660` 既不读也不写 `RDI`，`MayUseEntry(RDI)=0`，`localDefinitionPrefix` 返回 0，进而导致：
     - 412 处调用 `FUN_29a660` 全部 0 实参；
     - `FUN_29a660` 内的 0 证据调用还把 `qalloc_or_throw` 的最小元数拖成 0，声明退化为 `i64 (...)`。
2. **两级解引用间接调用缺 receiver/`this`（`hexx64` 实测 1,127 处两级加载间接调用中 37 处为 0 实参且基址正是入口形参）**：
   - 覆盖普通 `call`（如 `FUN_497e0`、`FUN_300250`、`FUN_31b970`）与 `tail call`（如 `FUN_215660`、`FUN_332f80`、`FUN_2fffe0`、`FUN_e4610`）。
   - 汇编均为 `mov (%reg), %rax; call/jmp *off(%rax)`，IR 在局部 SSA 前形态为 `load @REG -> inttoptr -> load -> [optional add/or/gep const] -> inttoptr -> load -> inttoptr -> call`。
   - 该基址寄存器在 `RegisterSummaryFlow` 中为 `Origin == ForwardedEntry && CallerInput == true`（函数体已读过该入口寄存器，但无本地写/显式拷贝），`localDefinitionPrefix` 在 `localCount == 0` 时只认 `copiesPrefix`，于是返回 0。

---

## 2. 并行拆单与零交集文件规划

采用双 worktree 并行 + 分级验收（两路改动文件集完全零交集，均仅编跑秒级小单测，不并发重链 559 MB 的 `notdec-native-llvm`）：

| 工单 | Worktree / 分支 | 修改文件（严格边界） | 独立 dsh 日志前缀 | 轻量验收 |
|---|---|---|---|---|
| **T1（A2：纯外部 thunk 直接调用转发）** | 主 worktree `/sn640/NotDec/external/NotDec-bin2llvm`（`main`） | `lib/passes/register/NativeLocalRegisterSSA.cpp`<br>`tests/native_register_localssa_test.cpp` | `/tmp/dsh-20261203-10-t1.*` | `ninja -C build native_register_localssa_test native_register_interface_test` + 运行 2 个单测 |
| **T2（B：两级解引用间接调用基址实参证据）** | 副 worktree `/sn640/NotDec-bin2llvm2`（`dev`，先 `reset --hard main`） | `lib/passes/register/RegisterExternalShapes.cpp`<br>`tests/native_register_interface_test.cpp` | `/tmp/dsh-20261203-10-t2.*` | `ninja -C build native_register_interface_test native_register_localssa_test` + 运行 2 个单测 |
| **T3（编排者合流 + 里程碑验收 + 可选 hints v4）** | 主 worktree（rebase + ff-only 合流后） | `logs/20261203-10-external-thunk-and-vcall-receiver-plan.md`、`/tmp/hexx64-semantic-hints-v4.json` | — | 构建 `notdec-native-llvm`、`fortune` x86_64/i386、`hexx64` 纯静态 + hints v3/v4、LLVM 22 verify、`--register-read-audit`、实参核查 |

---

## 3. 工单详细规格

### 3.1 工单 T1：纯外部 thunk 直接调用转发（A2）

- **参考位置**：
  - `lib/passes/register/NativeLocalRegisterSSA.cpp:365-425`（`runNativeLocalRegisterSSA` 前置阶段顺序）
  - `tools/notdec-native-llvm.cpp:1447-1463`（`notdec.preserved.functions` named metadata 格式）
  - `tests/native_register_localssa_test.cpp:525-620`（单测构造风格）
- **实现细节**：
  1. 在 `NativeLocalRegisterSSA.cpp` 匿名命名空间新增：
     - `readPreservedFunctionNames(const llvm::Module &)`：读取 `notdec.preserved.functions` named metadata 中的 `MDString` 名称集合。
     - `pureExternalThunkTarget(llvm::Function &function)`：判定 `function` 是否为纯转发到外部声明（或有限深度 thunk 链最终指向外部声明，防环）的 thunk：
       - `!function.isDeclaration()`、`!function.isIntrinsic()`、`!function.getName().starts_with("notdec.")`
       - `function.arg_empty()`、`function.getReturnType()->isVoidTy()`
       - `function.size() == 1`
       - 唯一基本块内除 debug/pseudo 指令外，仅有 **1 条 `llvm::CallInst`** 紧跟终止指令（`ReturnInst` 且无返回值，或 `UnreachableInst`）
       - `CallInst` 的直接 callee `target` 非空、不等于 `function`、`target->arg_empty()`、`target->getReturnType()->isVoidTy()`、`call->arg_empty()`、`call->getFunctionType() == target->getFunctionType()`、`!target->isIntrinsic()`、`!target->getName().starts_with("notdec.")`；若 `target->isDeclaration()` 直接返回 `target`，若 `target` 自身也是纯 thunk 则沿链解析（带 visited 防环）。
     - `forwardPureExternalThunks(llvm::Module &module)`：
       - 收集所有 `(thunk, targetExt)` 映射；
       - 对每个 `thunk`，遍历其 `uses()`，仅对直接调用该 `thunk` 且 `call->isCallee(&use)`、`call->getFunctionType() == targetExt->getFunctionType()`、`call->arg_empty()` 的 `CallBase` 执行 `call->setCalledFunction(targetExt)`（保留调用者自身的 tail 标记与 metadata）；
       - 转发完毕后，对每个满足 `thunk->hasLocalLinkage() && thunk->use_empty() && preserved.count(thunk->getName().str()) == 0 && !thunk->hasMetadata("notdec.register.pinned")` 的 `thunk`，调用 `thunk->eraseFromParent()`；外部链接或被取地址 / 在 `notdec.preserved.functions` / `@llvm.used` 中的 thunk 保留定义不动。
       - 返回转发的调用点数量。
  2. 在 `runNativeLocalRegisterSSA` 中，保持 `truncateKnownNoReturnCalls`、`truncateCallsiteHintNoReturnCalls`、`attachCallsiteVarArgHintMetadata` 原顺序不动，紧随 `attachCallsiteVarArgHintMetadata` 之后执行：
     ```cpp
     if (options.RunPreNormalization && forwardPureExternalThunks(module) > 0) {
       truncateKnownNoReturnCalls(module, externalPrototypes, nullptr,
                                  &declaredNoReturnFunctions);
     }
     ```
- **新增单测（`tests/native_register_localssa_test.cpp`）**：
  1. 内部链接纯外部 thunk 被直接调用：调用点转发至外部声明、死 thunk 被删除、调用者对 `RDI` 的本地写被推成外部实参（`!notdec.external_inputs` 包含 `RDI` 且生成 `call_in(@RDI)`）；
  2. 被 `notdec.preserved.functions` 或全局变量取地址引用的纯外部 thunk：直接调用被转发，thunk 定义保留；
  3. 非纯 thunk（调用前改写寄存器、或多基本块、或转发到内部非 thunk 函数）：不转发、不删除；
  4. 纯 thunk 指向已知 `noreturn` 外部函数（如外部原型标记 `NoReturn=true`）：转发后调用者的后续代码被截断为 `unreachable`。

### 3.2 工单 T2：两级解引用间接调用基址寄存器实参证据（B）

- **参考位置**：
  - `lib/passes/register/RegisterExternalShapes.cpp:438-515`（`localDefinitionPrefix` 证据语义）与 `1099-1135`（`inferIndirectCallInputs`）
  - `lib/passes/register/RegisterSummaryFlow.cpp:160-210`（`NativeRegisterCallsiteSlotEvidence` 字段含义）
  - `tests/native_register_interface_test.cpp:320-405`（间接调用端到端测试风格）
- **实现细节**：
  1. 在 `RegisterExternalShapes.cpp` 匿名命名空间新增辅助函数（不改 `inferIndirectCallInputs` 函数签名）：
     - `stripPointerAndIntCasts(const llvm::Value *value)`：剥离至多 4 层 `IntToPtrInst` / `PtrToIntInst` / `BitCastInst` / `AddrSpaceCastInst`（含 `Operator` cast 形态）。
     - `isRegisterAccessLoad(const llvm::LoadInst &load)`：判断是否带 `notdec.register.access` metadata 或从寄存器全局变量读取。
     - `matchTwoLevelVcallReceiverLoad(const llvm::CallBase &call)`：从 `call.getCalledOperand()` 反向匹配：
       - 外层：`fnPtrLoad = dyn_cast<LoadInst>(strip(calledOperand))`，且非寄存器读；
       - 中间可选常量偏移：对 `strip(fnPtrLoad->getPointerOperand())`，若是 `BinaryOperator`（`Add` / `Or` 且另一操作数为 `ConstantInt`）则剥到非常量操作数，若是 `GetElementPtrInst` 且 `hasAllConstantIndices()` 则剥到 `getPointerOperand()`，否则原样保留（覆盖 0 偏移虚表槽 0 `call *(%rax)`）；
       - 内层：`vptrLoad = dyn_cast<LoadInst>(strip(vtablePtr))`，且非寄存器读；
       - 基址寄存器读：`regLoad = dyn_cast<LoadInst>(strip(vptrLoad->getPointerOperand()))`（基址侧**不**允许常量偏移，避免把结构体成员字段指针误判为 `this`）；其 stripped 指针操作数为 `const llvm::GlobalVariable *regGlobal`。
       - 返回 `(regLoad, regGlobal)`。
     - `isRegisterUnmodifiedBetween(const llvm::LoadInst &regLoad, const llvm::CallBase &call, const llvm::GlobalVariable &regGlobal)`：
       - 同基本块检查：`regLoad.getParent() == call.getParent()`，从 `regLoad.getNextNode()` 走到 `&call` 期间，不存在：
         - 写入 `regGlobal` 的 `StoreInst`；
         - 写入 `regGlobal` 的 `notdec.partial_write.*` 调用；
         - 任何非 intrinsic 且非 `notdec.partial_read.*` / `notdec.register.native_frame.keep` 的 `CallBase`（会 clobber ABI 寄存器）。
     - `inferTwoLevelVcallIntegerPrefix(const llvm::CallBase &call, llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> integerSlots)`：
       - 调 `matchTwoLevelVcallReceiverLoad(call)` 得到 `(regLoad, regGlobal)`；
       - 在 `integerSlots` 中查找 `slot.Kind == NativeRegisterCallInputSlotKind::Register && slot.UnitName == regGlobal->getName()` 的索引 `idx`；
       - 新鲜度要求（二选一）：
         1. `isRegisterUnmodifiedBetween(*regLoad, call, *regGlobal)`，或
         2. `integerSlots[idx].Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry`（跨块 CSE 场景：正向流已证明入口到该调用点所有路径未修改该寄存器）。
       - 前缀安全护栏：对所有 `k <= idx` 均要求：
         - `integerSlots[k].Kind == NativeRegisterCallInputSlotKind::Register`；
         - 且 `integerSlots[k].Origin == NativeRegisterCallsiteValueOrigin::LocalDefinition || integerSlots[k].ExplicitCopy || (integerSlots[k].Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry && integerSlots[k].CallerInput)`。
         （确保绝不拉入 `MayUseEntry=0` 的寄存器，不会凭空制造任何新的残留寄存器读。）
       - 全部满足返回 `idx + 1`，否则返回 `0`。
  2. 在 `inferIndirectCallInputs`（`RegisterExternalShapes.cpp:1109-1114`）中：
     ```cpp
     unsigned integerCount = localDefinitionPrefix(integerSlots);
     integerCount = std::max(
         integerCount,
         inferTwoLevelVcallIntegerPrefix(*callsite.Call, integerSlots));
     unsigned floatCount = localDefinitionPrefix(floatSlots);
     ```
- **新增单测（`tests/native_register_interface_test.cpp`）**：
  1. `load(load(@RDI) + 8)` 的间接 `tail call` 与普通 `call`（覆盖 `FUN_215660` / `FUN_497e0`）：推断出 1 个 `RDI` 实参，重写后传递 `%RDI.arg`，0 条残留寄存器读；
  2. `load(load(@RDI))` 0 偏移虚表槽 0 调用：推断出 1 个 `RDI` 实参；
  3. `load(load(@RSI) + 24)` 且入口读过 `@RDI`（覆盖 `FUN_300250`）：推断出 `(RDI, RSI)` 2 个实参；
  4. 负例 1：`load(load(@RSI) + 24)` 但 `@RDI` 从未被函数读/写（`CallerInput=false`）：护栏拦截，不强行合成 2 参，不产生 `%RDI.entry` 残留读；
  5. 负例 2：单级加载 `load(@RDI + 8)`（普通回调函数字段）：不触发；
  6. 负例 3：`load @RDI` 与间接调用之间有对 `@RDI` 的写或中间普通调用：不触发。

---

## 4. 里程碑验收标准（T3）

1. 两路单测全绿、`git diff` 审计通过、线性合流至 `main`；
2. `fortune` x86_64 与 i386 端到端回归通过（LLVM 22 `llvm-as` + `opt -passes=verify`，reads 不回归：x86_64=0, i386<=11）；
3. `hexx64` 从 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc`（`--start-stage local-register-ssa`）实测：
   - 纯静态（`/tmp/m8-hexx-static.ll`）：`llvm-as` + `opt -passes=verify` 通过，`unknown=0`、`poison=0`，`reads <= 51`；`FUN_29a660` 的 412 处调用全部转发到 `@qalloc_or_throw` 且携带 size 实参；两级加载间接调用 `arg-zero` 从 36 降至 0（日志 08 的 6 处 + `FUN_497e0` 等全部带 `this` 实参）；
   - `--semantic-hints` v3（`/tmp/hexx64-semantic-hints-v3.json`）与 v4（补充 `qalloc_or_throw` 等必要原型）：`reads <= 5`，`unknown=0`、`poison=0`，`verify` 通过；
   - 人工抽查 `FUN_4b950`、`FUN_e0450`、`FUN_1d8100`、`FUN_215660`、`FUN_332f80`、`FUN_2fffe0`、`FUN_300250`、`FUN_31b970`、`FUN_497e0` 的最终 IR 语义与汇编一致。

---

## 5. 实测与验收记录

### 5.1 提交与并行执行记录

采用双 worktree 并行 + 独立 `dsh` 会话（每单新开 session、严格零交集文件边界、轻量小单测验收）+ 编排者审计后线性合流至 `main`：

- **`8fc9b9b`**（T1，主 worktree，A2 纯外部 thunk 直接调用转发）：
  - 修改 `lib/passes/register/NativeLocalRegisterSSA.cpp`、`tests/native_register_localssa_test.cpp`（新增 4 组单测）；
  - 额外保守护栏：仅删除因本次转发而变死的 thunk，不误删转发前本就 0 调用者的函数（如 `call_declared_noreturn`）。
- **`ee86a82`**（T2，副 worktree `/sn640/NotDec-bin2llvm2` 并行实施，rebase + ff-only 合流，B 两级解引用间接调用基址实参证据）：
  - 修改 `lib/passes/register/RegisterExternalShapes.cpp`、`tests/native_register_interface_test.cpp`（新增 6 组正负例单测）。
- **`9bf6972`**（T2b，副 worktree 独立新 session 聚焦增强，ff-only 合流）：
  - 首轮 `hexx64` 验收发现剩余 14 处 `arg-zero` 两级虚调用（如 `FUN_4f870`、`FUN_289f20`）均因 `001` 快照残留同基本块未前向的 `store %vptr, @RAX; %RAX = load @RAX`；
  - 新增 `peelSameBlockRegisterStoreLoad` 穿透同基本块临时寄存器 store-to-load 转发（遇 clobber 调用或宽不匹配/partial_write 停止），并在 `tests/native_register_interface_test.cpp` 补 1 组单测。

### 5.2 单测与 `fortune` 双架构回归（`9bf6972`）

- 单测：`native_register_localssa_test`、`native_register_interface_test`、`native_register_demand_test` 全绿通过；
- `fortune x86_64`：`WALL=0.58s`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=0 (0/0/0/0)`；
- `fortune i386`：`WALL=0.64s`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=11 (11/0/0/0)`。

### 5.3 `hexx64.so` 里程碑增量快照验收（`9bf6972`，起点 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`）

| 模式 | 墙钟 s | reads（entry/range） | unknown / poison | verify | `FUN_29a660` 残余 | `@qalloc_or_throw` 声明与调用元数分布 | 两级虚调用 `arg-zero`（原 36） |
|---|---:|---|---|---|---|---|---|
| 改动前基线（v3，`36118d3`） | 106.07 | 5 (4/1) | 0 / 0 | OK | 412 处 0 参调用 | `i64 (...)`（412 处经 thunk 缺 size） | 36 |
| **纯静态（`9bf6972`）** | **109.08** | **51 (30/21)** | **0 / 0** | **OK** | **0（全部转发并清除）** | `i64 (i64, ...)`，`{1: 1043, 2: 29, 3: 13, 4: 22}`（共 1,107，0 条 0 参） | **2**（降 34 处） |
| **hints v3（`ee86a82`）** | **105.06** | **5 (4/1)** | **0 / 0** | **OK** | **0** | `i64 (i64, ...)`（同上） | 14（T2b 前） |
| **hints v4（`9bf6972`）** | **106.64** | **5 (4/1)** | **0 / 0** | **OK** | **0** | **`i64 (i64)`，`{1: 1107}`（100% 精确 1 参）** | **2**（降 34 处） |

补充说明：
- `/tmp/hexx64-semantic-hints-v4.json` 在 v3 基础上仅新增 `"qalloc_or_throw": {"fixed_args": 1, "max_return_registers": 1}`，消除 64 处噪声尾参。
- `FUN_166a20`（`dstr_tinfo` thunk）同样自动转发并清除，`@dstr_tinfo` 在纯静态下直接收成 `declare i64 @dstr_tinfo(i64)`。
- 真实 IR 语义抽查（与汇编逐一核对一致）：
  - `FUN_4b950`：`call i64 @qalloc_or_throw(i64 592)`、`call i64 @qalloc_or_throw(i64 792)`；
  - `FUN_e0450`：`call i64 @qalloc_or_throw(i64 32)`；
  - `FUN_1d8100`：`call i64 @qalloc_or_throw(i64 32)`、`call i64 @qalloc_or_throw(i64 24)`；
  - `FUN_215660` / `FUN_332f80` / `FUN_2fffe0`：`tail call void %1(i64 %RDI.arg)`；
  - `FUN_300250`：`call void %0(i64 %RDI.arg, i64 %RSI.arg)`；
  - `FUN_31b970`：`call void %1(i64 %RDI.arg)`、`call void %3(i64 %RDI.arg)`；
  - `FUN_497e0` / `FUN_e4610` / `FUN_4f870` / `FUN_289f20`：均已显式传递 `i64 %RDI.arg`。
- 最终产物：`/tmp/m8-hexx-static.ll`、`/tmp/m8-hexx-hints-v4.ll`、`/tmp/hexx64-semantic-hints-v4.json`。
