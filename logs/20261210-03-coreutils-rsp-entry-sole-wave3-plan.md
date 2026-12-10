# 20261210-03 Coreutils RSP.entry sole-unit 残留（cp/install/mv/users 等）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：case 整体仅剩 `RSP` 一个 unit 的残留读，形态为各函数入口的 `%RSP.entry = load i64, ptr @RSP`（带 `!notdec.register.summary_ssa.entry`），kind=`entry`
- **受影响范围**：10 个 case-instance 共 29 条读：`O0/cp`(6，分布 6 个函数)、`O0/install`(4)、`O0/mv`(4)、`O0/numfmt`(3)、`O0/pinky`(1)、`O0/users`(1)、`O2/install`(4)、`O2/mv`(4)、`O2/users`(1)、`Os/users`(1)。另注：`cp` 的 O2/O3/Os 各有 `RSP=6` 但混有 RDX 读（不在本类 sole-unit 口径内，但同为 `%RSP.entry` 形态，Reviewer 可顺带核对）。
- **建议分支名**：`fix/rsp-entry-sole-wave3`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O0/users`（总 1 读）与 `gcc13/O0/cp`（总 6 读、sole unit）的 `audit.txt`：

```text
# O0/users
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 store=1
  units: RSP=1

# O0/cp
Native register read audit: reads=6 entry=6 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=6
  units: RSP=6
```

代表性残留读：`O0/cp` 六个函数 `FUN_5eb3/FUN_10461/FUN_9ba6/FUN_9f0f/FUN_a891/FUN_ca71` 各一条 `%RSP.entry`；`O0/users` 为 `FUN_5b7e:%RSP.entry`。

Dispatcher 代表 trace（只读，未做根因分析）：

```text
$ TOOL O0/users/out.ll --register-read-audit --register-read-trace 'FUN_5b7e:%RSP.entry'
FUN_5b7e:RSP.entry RSP[0:64] kind=entry unobserved=false survival=
  [store]
    arg#1 -> FUN_738e(RSI.arg) -> FUN_738e:<badref>
  [address]
    arg#1 -> FUN_738e(RSI.arg) -> FUN_738e:unique_6b00_836
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O0/cp/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_5b7e:%RSP.entry'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0 --cases cp \
  --run-id repro-rsp-entry-wave3 --jobs 1 --start-stage stack-frame-rewrite
```


---

## 3. Reviewer 根因分析与修复规划（2026-12-10）

逐一排查 10 个受影响 case-instance 共 29 条 `%RSP.entry` 残留读（对照 `001-stack-frame-rewrite-after.bc`、`002-local-register-ssa-after.bc`、`out.ll` 与 ELF 反汇编），确认全部 29 条读 100% 归因于**内部栈参数处理的 3 个独立实现缺陷**，且**3 个缺陷在当前 `main` 上均造成真实语义误编译（silent miscompilation）**；**均不涉及 `Arch2.md` 分析阶段增减**（纯 bug 修复，走 Stage D 情况 1）。

### 3.1 根因拆解

#### RC-1：取地址逃逸的入口栈参数被 `rewriteStackParamLoads` 忽略（4 / 29 条：`O0/users` `FUN_5b7e`、`O2/users` `FUN_3290`、`Os/users` `FUN_2f96`、`O0/pinky` `FUN_6efb`，均为 gnulib `add_utmp`）

- **真实语义**：`add_utmp` 按值在栈上接收 `struct utmp_alloc a`（`+8..+40`），函数内取字段地址 `lea 0x28(%rbp), %rsi`（即 `%RSP.entry + 32` = `&a.alloc`）传给 `xpalloc`（`FUN_738e`/`FUN_3180`/`FUN_2eca`/`FUN_88a1`），`xpalloc` 通过该指针原地修改 `a.alloc`，随后 `add_utmp` 再次读取 `0x28(%rbp)` 得到更新后的容量并写回 sret。
- **代码缺陷**：`NativeRegisterInterfaceRewrite::rewriteStackParamLoads`（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:3486-3662`）只扫描以 `EntryStackPointer + off` 为指针操作数的 `LoadInst` / `StoreInst`，完全不检查**取地址逃逸使用**（如 `add i64 %RSP.entry, 32` 作为实参传给 `call`、存入内存、或用于动态索引）。
- **误编译后果**：
  - `O0/users`：`stack+32` 被误判为未修改（`mutated=false`），后续对 `[%RSP.entry + 32]` 的读取被直接替换成过期入口值 `%"stack+32.arg"`，`xpalloc` 的写回完全丢失；
  - `O2/users`、`Os/users`：`stack+24`（`i128` 覆盖 `[24, 40)`）已创建 `%"stack+24.local"`，但传给 `xpalloc` 的仍是原始 `add i64 %RSP.entry, 32`，导致 `xpalloc` 写死栈而后续 load 读未更新的 `%"stack+24.local.ptr"`。
- **修复规格**：
  - 在 `rewriteStackParamLoads` 中扫描函数内所有解析到 `EntryStackPointer + off`（`off >= 0`）的整数/指针值，找出所有**叶级地址逃逸 `Use`**（既不是已解析 `LoadInst`/`StoreInst` 的指针操作数，其用户也不是另一个解析到 `EntryStackPointer + off2` 的纯地址传递/加减/转型指令）。
  - 若存在至少一条叶级地址逃逸落入函数某个栈形参槽 `[slot.StackOffset, slotEnd)` 内（且总跨度 `[minOffset, maxEnd)` 不超 65536 字节、且不存在跨 `[minOffset, maxEnd)` 边界的 store）：
    - 在入口块创建一个连续局部缓冲 `%stack_params.local = alloca [spanBytes x i8], align 16`（覆盖 `[minOffset, maxEnd)`），将每个栈形参初始值写入对应偏移 `slot.StackOffset - minOffset`（注意按偏移降对齐）；
    - 将 `[minOffset, maxEnd)` 内所有 `LoadInst`/`StoreInst` 全部改指向 `%stack_params.local + (access.Offset - minOffset)`；
    - 将所有落入栈形参槽的叶级地址逃逸 `Use` 替换为 `GEP(i8, %stack_params.local, escape.Offset - minOffset)`（若原使用类型为整数则包 `ptrtoint`；若用户是 `PHINode` 则在前驱块 terminator 前插入）。
  - **Soundness 护栏**：
    - 仅当逃逸偏移确实落入已知栈形参槽 `[slot.StackOffset, slotEnd)` 时才触发统一局部缓冲；落在该范围外（如返回地址 `+0` 或未知高偏移）的逃逸保持原样不误改；
    - 使用单一连续 `[spanBytes x i8]` alloca 覆盖全部栈形参区间，确保即使 callee 通过 `&first_field` 跨字段访问同一按值传入结构体，相邻字段相对偏移与 ABI 完全一致；
    - 无地址逃逸的普通函数保持原有逐槽快路径零改动。

#### RC-2：部分重叠的入口栈参数区间未合并（3 / 29 条：`O0/numfmt` `FUN_2da9`、`FUN_2f2d`、`FUN_3733`）

- **真实语义**：SysV x86-64 下 `long double`（`x86_fp80`）在栈上占 16 字节（`+8..+24`，其中 `+8..+18` 为 10 字节有效载荷、`+18..+24` 为 6 字节填充）。GCC `-O0` 在函数体内既用 `fldt`/`fstpt` 读写 `[%RSP.entry + 8]`（`x86_fp80` / `i80`，`[8, 18)`），又用两条 `movq`（`load i64` at `+8` 与 `+16`，即 `[8, 16)` 与 `[16, 24)`）把修改后的 16 字节拷贝到传出栈帧调用子函数。
- **代码缺陷**：`appendInternalStackParams`（`lib/passes/register/RegisterSignatureSlots.cpp:550-572`）只折叠**完全包含的整型子槽**（`outer.isIntegerTy() && slot.isIntegerTy() && outer.start <= slot.start && slot.end <= outer.end`），未合并**部分重叠区间**（`[8, 18)` 与 `[16, 24)`）及浮点外层槽（`x86_fp80` `[8, 18)` 与 `i64` `[16, 24)`）。
- **误编译后果**：生成两个重叠形参 `i80/x86_fp80 %"stack+8.arg"` 与 `i64 %"stack+16.arg"`；随后 `rewriteStackParamLoads` 将 `store x86_fp80` 改写进 `%"stack+8.local"`，但在处理 `stack+16` 时因 `store x86_fp80`（`[8, 18)`）跨过 `stack+16` 起点触发 `unsafe = true` 而跳过，导致低 8 字节读修改后的 `stack+8.local`、高 2 字节（指数+符号）读未修改的原始 `[%RSP.entry + 16]`，产生分裂存储误编译，并留下 `%RSP.entry` 与无用形参 `%"stack+16.arg"`。
- **修复规格**：
  - 在 `appendInternalStackParams`（`RegisterSignatureSlots.cpp:550-575`）中，对按 `(StackOffset asc, StackSize desc)` 排序后的 `ordered` 做通用重叠区间归并：
    - 若 `slot.StackOffset < prevEnd`：
      - 若 `slotEnd <= prevEnd`（被 `prev` 完全包含）：直接丢弃 `slot`（不再要求两边都是整数类型；`extractStackSlotValue` 与 local alloca 均已支持 `x86_fp80`/`i80`/整数提取）；
      - 若 `slotEnd > prevEnd`（部分重叠）且 `mergedSize = slotEnd - prev.StackOffset <= 64`（对齐 `canLoadStackSlotFromFrameBefore` 的 64 字节字节掩码上限）：将 `prev` 扩张为并集整型槽 `[prev.StackOffset, slotEnd)`（`StackSize = mergedSize`, `SizeBits = mergedSize * 8`, `LlvmType = i(mergedSize*8)`, `Kind = IntegerStack`）。
  - **额外 soundness 加固（`findStackStoreBefore`）**：在 `NativeRegisterInterfaceRewrite.cpp:2229-2342` 中，若多条不同偏移的窄 store 命中宽槽（如两条 `store i64 0` 分别写 `+0` 和 `+8` 拼 `i128`），不能仅因 `ValueOperand` 指针相等就返回单条窄 store 做 `zext`；需要求被返回的单条 store 起始偏移等于 `frameOffset` 且若存在其他偏移的重叠 store 则标记冲突退回 `canLoadStackSlotFromFrameBefore` 整槽 `load`。

#### RC-3：动态 `RSP`（VLA/`alloca`）调用点丢失调用点 SP 值 + `callerFrameOffsetForStackSlot` 错误回退到 `frame+0`（22 / 29 条：`O0/cp`(6)、`O0/install`(4)、`O2/install`(4)、`O0/mv`(4)、`O2/mv`(4)；另覆盖 `O2/O3/Os/cp` 中同形态的 6 条 `RSP` 读）

- **真实语义**：`cp`/`install`/`mv` 中的 `copy_internal` 等函数包含动态 `alloca`（栈探测循环 `sub $4096, %rsp` + `sub %reg, %rsp`）。动态分配之后的调用点（如 `FUN_695c -> FUN_5eb3`、`FUN_cdff -> FUN_9ba6/FUN_9f0f/FUN_a891/FUN_ca71`、`FUN_c3b0 -> FUN_6e60/FUN_abc0/FUN_1a3b0/FUN_c3b0`）通过 `push` 在当前动态 `%RSP` 处依次压入栈实参，在 `002-local-register-ssa-after.bc` 中呈现为对 `inttoptr(add %SP_base, C_i)` 的连续 `store`。
- **代码缺陷**：
  1. Phase 1 `captureCallsiteStackPointerOffsets`（`NativeLocalRegisterSSA.cpp:223-295`）只记录相对 `notdec_stack.native` 为常量的 `!notdec.callsite_sp_offset`；动态 `RSP` 调用点拿不到静态偏移，Phase 1 又擦掉了 `@RSP` 写，导致 Phase 2/3 完全丢失调用瞬间的 `%sp_at_call` SSA 值。
  2. `callerFrameOffsetForStackSlot`（`NativeRegisterInterfaceRewrite.cpp:2200-2221` 与 `NativeRegisterDemandAnalysis.cpp:1156-1180`）在缺少 `!notdec.callsite_sp_offset` 且 `NativeStackAddressAnalysis` 未知时，盲目 `return delta`（把调用点 SP 假定成 `notdec_stack.native + 0`！）。
- **误编译后果**：
  - 在 `O0/cp` 的 `FUN_cdff -> FUN_9ba6/FUN_a891/FUN_ca71` 上，因为 `notdec_stack.native + 0` 恰好有一个无关局部变量的 `store i64 1`，导致 **静默把无关常量 `i64 1` 当成 `stack+8.arg` 传入**，并把其余栈参数（`stack+16..+32`）全部裁掉；
  - 在 `FUN_5eb3`/`FUN_10461`/`FUN_9f0f` 及 `O2/mv`/`O2/install` 全部 4 个函数上，`refineInternalStackParams` 把全部栈形参裁成 0，callee 体内全部 `[%RSP.entry + 8..48]` 读残留。
- **修复规格**：
  1. **临时辅助声明（`include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h` + `lib/intrinsics/NativeRegisterBoundary.cpp`）**：
     - 新增临时锚点 helper `notdec.register.callsite_sp.iW(iW %sp, i64 callsiteId)`（附带 `!notdec.callsite !{i64 callsiteId}`，属性与 `notdec.reg.call_in` 相同：`nounwind`, `willreturn`, `nosync`, `inaccessiblemem(readwrite)`）；前缀 `notdec.register.` 已被 `isNotDecRegisterHelperCall` 自动排除，绝不触发 `parseNativeRegisterBoundary`、变参尾参或寄存器读统计。
  2. **Phase 1 捕获（`NativeLocalRegisterSSA.cpp`、`RegisterEliminationInternal.h`、`FunctionBuilderSsa.cpp`）**：
     - 在 `captureCallsiteStackPointerOffsets` 中检测函数内是否存在 `@RSP`/`@ESP` 的 `store`（`hasStackPointerStore`）；对可分析调用点，若无法解析到合法 `NativeFrame` 静态偏移且 `hasStackPointerStore` 为真，登记到 `SignatureRewriteState::DynamicSpCallsites`；
     - 在 `FunctionBuilder::emitLocalCallEvidence` 中，若调用点属于 `DynamicSpCallsites`（且未发过 `EmittedCallsiteSp`），通过非重入路径（先 `tryCurrentCoveredAccess`，否则对 `plannedRangesCovering` 逐段调 `localRangeValueAtCall` + `tryCommonExtractSourceAccess`/`insertBitsIntoInteger`）拼出调用前全宽栈指针 SSA 值 `%sp_at_call`，调用 `createNativeCallsiteSp(builder, spValue, callsiteIdFor(call))` 发在 `call` 之前；随后 `runLocalSimplification` 自动将 `%sp_at_call` 与同块 `push` store 地址折到同一 SSA 基底。
  3. **Phase 2 支持（`NativeRegisterDemandAnalysis.cpp`）**：
     - `nativeFrameEscapes` 允许 `isNativeCallsiteSpName` 作为非逃逸终端（与 `notdec.register.native_frame.keep` 同等）；
     - `index()` 同步按 `callsiteId` + 同块向后匹配建立 `CallsiteSpByOwner`；
     - `callerFrameOffsetForStackSlot` 若该 call 存在动态 `callsite_sp` 锚点，**直接返回 `std::nullopt`**（绝不误回退到 `notdec_stack.native + delta`）；
     - `initializeOutgoingStackArguments` 对带动态 `callsite_sp` 锚点的 call，匹配 `inttoptr(affine(%sp_at_call) + delta)` 的到达 store 并将其 value 纳入观察根。
  4. **Phase 3 消费与清理（`NativeRegisterInterfaceRewrite.cpp`）**：
     - `indexCallsiteBindings()` 建立 `CallsiteSpByOwner`；
     - `callerFrameOffsetForStackSlot` 若 `CallsiteSpByOwner.count(&call) != 0`，返回 `std::nullopt`（彻底杜绝把无关 `notdec_stack.native + 0` 误传给动态 SP 调用点）；
     - 新增仿射分解 `decomposeAffineInt` + 动态到达写查找 `findDynamicStackStoreBefore`（有界反向 CFG，遇任何中间可分析调用点或可能别名的非 disjoint 写即停止，确保 soundness）与多写字节覆盖检查 `canLoadDynamicStackSlotBefore`（在调用点生成 `load <target>, ptr (inttoptr (add %sp, delta)), align 1`），接入 `canReadStackSlotBefore` 与 `buildStackArgForSlot`；
     - 在 `finalize()` 中、`runInterfaceSimplification` 之前擦除全部 `notdec.register.callsite_sp.*` 调用指令与死声明，确保零残留 helper / 零额外 `%RSP` 读。

### 3.2 允许修改的文件白名单与参考行号

- `include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h`（L70-L106）
- `lib/intrinsics/NativeRegisterBoundary.cpp`（L20-L160、文件末尾）
- `lib/passes/register/RegisterEliminationInternal.h`（L306-L370、L1125-L1140）
- `lib/passes/register/NativeLocalRegisterSSA.cpp`（L220-L296、L790-L850）
- `lib/passes/register/FunctionBuilderSsa.cpp`（L1228-L1535）
- `lib/passes/register/RegisterSignatureSlots.cpp`（L491-L576）
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（L185-L205、L522-L599、L1156-L1255）
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（L1545-L1594、L2200-L2585、L3486-L3662、L3842-L3915）
- `tests/native_register_interface_test.cpp`（文件末尾 L5970-L6042 新增正/负例单元测试）

### 3.3 单元测试规格（全部加入 `tests/native_register_interface_test.cpp`）

1. **RC-1 正例（address-taken stack param）**：callee 接收栈参数 `stack+8` 与 `stack+16`，把 `add i64 %RSP.entry, 16` 传给外部修改函数 `mutate(ptr)`，随后再读 `[%RSP.entry + 16]` 写入 sink；验证：
   - callee 仍有合法栈形参；
   - 生成连续局部缓冲 `stack_params.local`，`mutate` 的实参来自 `ptrtoint(gep stack_params.local, 8)` 且后续 load 读自同一 `stack_params.local`（非过期入口形参）；
   - 模块中 `@RSP` load 数为 0，LLVM verifier 通过。
2. **RC-1 负例（out-of-range escape guard）**：callee 接收 `stack+8 (i64)`，同时存在越界取地址 `add i64 %RSP.entry, 40` 传给外部函数；验证越界取地址不被误改写到 `stack_params.local` 越界偏移（保守保留）。
3. **RC-2 正例（partially overlapping `x86_fp80` + `i64` stack param）**：callee 对 `[%RSP.entry + 8]` 执行 `load x86_fp80`、`store x86_fp80`、`load i64`，同时对 `[%RSP.entry + 16]` 执行 `load i64`；caller 写入两个 `i64` 到传出栈槽；验证：
   - 合并为单个 `i128 %"stack+8.arg"`（无重叠 `stack+16.arg`）；
   - `store x86_fp80` 与两个 `load i64` 全部指向同一个 `%"stack+8.local"`；
   - `@RSP` load 数为 0，LLVM verifier 通过。
4. **RC-3 正例（dynamic-RSP / VLA callsite stack args）**：caller 含 `notdec_stack.native`（且 `frame+0` 存有无关常量 `999`）并执行动态 `sub %RSP, %dyn` 后再压入两个栈实参 `0xaaa`、`0xbbb` 调用内部 callee；验证：
   - Phase 1 生成 `notdec.register.callsite_sp.*`，Phase 3 正确提取 `0xaaa`、`0xbbb`（绝不误传 `frame+0` 的 `999`！）；
   - callee 恢复 2 个栈形参，模块中 `@RSP` load 数为 0、无残留 `notdec.register.callsite_sp.*` 调用/声明，LLVM verifier 通过。
5. **RC-3 负例（intervening call clobber guard）**：caller 在动态 SP 下写入栈槽后经过一条中间可分析调用再调目标 callee；验证不跨过中间调用窃取旧 push 值，且绝不误回退到 `notdec_stack.native + 0`。

### 3.4 工单拆解

- **工单 T1（RC-1 + RC-2 + RC-3 全套实现与单元测试）**：单次聚焦工单在 `$WT` 内完成上述 3 处修复与 5 组正/负例单测，轻量验收仅编译运行 `native_register_interface_test`、`native_register_demand_test`、`native_register_stack_test`（不重链 `notdec-native-llvm`，不跑全量 `ctest`）。
- **Reviewer 验收**：审计全量 `git diff`，编跑目标单测 + 重链 `notdec-native-llvm`，对全部 10 个 Coreutils case-instance（及 `O2/cp` 对照）重跑 `--start-stage local-register-ssa` / 全量验收、LLVM 22 verify、`--register-read-audit` 指标对比与真实 IR 语义抽检。


---

## 4. 实现摘要、验收结果与真实 IR 语义抽检（2026-12-10）

### 4.1 实施工单与改动摘要

经两轮聚焦 `dsh` 工单（T1：RC-1/RC-2/RC-3 实现与 5 组单测；T2：单条更宽写及 SysV 10 字节 `i80`/`x86_fp80` 栈槽高半段切片提取 + 单测）完成全部修复并经 Reviewer 逐文件审计：

- `include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h`、`lib/intrinsics/NativeRegisterBoundary.cpp`：新增临时锚点 helper `notdec.register.callsite_sp.iW(iW %sp, i64 callsiteId)`（`isNativeCallsiteSpName` / `createNativeCallsiteSp` / `parseNativeCallsiteSp`），属性与 `call_in` 一致，前缀 `notdec.register.` 自动排除于可分析调用与边界节点之外。
- `lib/passes/register/RegisterEliminationInternal.h`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/FunctionBuilderSsa.cpp`：Phase 1 识别动态 SP（存在 SP 写且无静态 `NativeFrame` 偏移）调用点，并在 `emitLocalCallEvidence` 中以非重入方式拼装调用瞬间全宽 SP SSA 值发出 `callsite_sp` 锚点。
- `lib/passes/register/RegisterSignatureSlots.cpp`：`appendInternalStackParams` 升级为通用重叠区间归并（完全包含直接折叠、部分重叠且并集 ≤64B 扩张为整型槽）。
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：`nativeFrameEscapes` 放行 `callsite_sp` 锚点，索引 `CallsiteSpByOwner`，动态调用点禁止 `callerFrameOffsetForStackSlot` 回退到 `frame+0`，改为按仿射偏移播种动态传出栈实参 store。
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：
  - RC-1：`rewriteStackParamLoads` 扫描叶级 `EntryStackPointer` 取地址逃逸；命中任一栈形参槽时分配统一连续局部缓冲 `stack_params.local`（`[minOffset, maxEnd)`），统一改写槽内 load/store 与叶级逃逸（槽外逃逸与跨界 store 保守跳过）；
  - RC-2/T2：`findStackStoreBefore` / `stackStoreForSlot` 增 `outRelativeBytes`，严禁高偏移窄写冒充整槽值、严禁多条未全覆盖同值写误做 `zext`，同时支持单条更宽写及 SysV 10 字节 `i80`/`x86_fp80` 写入 16 字节对齐槽时经 `extractStackSlotValue` 按相对偏移切片提取；
  - RC-3：索引 `CallsiteSpByOwner`，禁止回退 `frame+0`，通过仿射分解与有界反向 CFG（遇中间可分析调用或未知非 `NativeFrame` store 立即停止）恢复动态 SP 调用点栈实参，并在 `finalize()` 简化的前一步彻底擦除全部 `callsite_sp` 调用与死声明。
- `tests/native_register_interface_test.cpp`：新增 6 组正/负例单元测试并接入 `main()`：
  - `testAddressTakenStackParamRewritesToUnifiedLocal`
  - `testOutOfRangeStackParamEscapeIsNotRewritten`
  - `testPartiallyOverlappingFp80AndI64StackParamMerges`
  - `testDynamicSpCallsiteRecoversStackArgsWithoutFrameZeroFallback`
  - `testDynamicSpCallsiteDoesNotStealAcrossInterveningCall`
  - `testStoreI80ExtractsHighSliceForPaddedStackSlot`

### 4.2 单元测试与基准指标对比

**单元测试（全部退出码 0）**：
- `native_register_interface_test`：PASS（exit=0）
- `native_register_demand_test`：PASS（exit=0）
- `native_register_stack_test`：PASS（exit=0）
- `native_register_localssa_test`：PASS（exit=0）

**全部 10 个受影响 Coreutils case-instance（及 `O2/cp`、`fortune` 对照）复测**（从 `001-stack-frame-rewrite-after.bc` 以 `--start-stage local-register-ssa` 重跑，全部经 LLVM 22 `llvm-as` + `opt -passes=verify` 校验通过，且残留 `notdec.register.callsite_sp` 均为 0）：

| Case | 修复前 reads (units) | 修复后 reads (units) | `llvm-as` / `verify` | `callsite_sp` 残留 |
|---|---|---|---|---:|
| `gcc13/O0/users` | 1 (`RSP=1`) | **0** | OK / OK | 0 |
| `gcc13/O2/users` | 1 (`RSP=1`) | **0** | OK / OK | 0 |
| `gcc13/Os/users` | 1 (`RSP=1`) | **0** | OK / OK | 0 |
| `gcc13/O0/pinky` | 1 (`RSP=1`) | **0** | OK / OK | 0 |
| `gcc13/O0/numfmt` | 3 (`RSP=3`) | **0** | OK / OK | 0 |
| `gcc13/O0/cp` | 6 (`RSP=6`) | **0** | OK / OK | 0 |
| `gcc13/O0/install` | 4 (`RSP=4`) | **0** | OK / OK | 0 |
| `gcc13/O2/install` | 4 (`RSP=4`) | **0** | OK / OK | 0 |
| `gcc13/O0/mv` | 4 (`RSP=4`) | **0** | OK / OK | 0 |
| `gcc13/O2/mv` | 4 (`RSP=4`) | **0** | OK / OK | 0 |
| **目标 10 case 合计** | **29 (`RSP=29`)** | **0** | **10/10 OK** | **0** |
| 对照 `gcc13/O2/cp` | 23 (`RSP=6, RDX=17`) | 17 (`RSP=0, RDX=17`) | OK / OK | 0 |
| 对照 `fortune/x86_64` | 0 | **0** | OK / OK | 0 |
| 对照 `fortune/i386` | 19 (Arch2 基线) | **8** | OK / OK | 0 |

### 4.3 真实 IR 语义抽检结论

1. **`O0/users` (`FUN_5b7e` = `add_utmp`)**：入口分配 `%stack_params.local = alloca [116 x i8], align 16` 并写入全部栈形参；向 `FUN_738e` (`xpalloc`) 传入 `ptrtoint ptr %stack_params.local.slot.ptr179 (+24)`，调用后下一条指令直接从同一 `%stack_params.local.slot.ptr179` 读回更新后的容量，彻底消除原过期形参误编译与 `%RSP.entry`。
2. **`O0/numfmt` (`FUN_5628 -> FUN_4d90 -> FUN_2da9 -> FUN_2d8e`)**：`FUN_5628` 对 10 字节 `i80` 分别生成 `trunc i80 to i64`（尾数）与 `trunc (lshr i80, 64) to i64`（指数+符号）传给 `FUN_4d90`；`FUN_4d90` 拼成 `i128` 传给 `FUN_2da9`；`FUN_2da9` 使用统一 `%"stack+8.local" = alloca i128` 承载 `store x86_fp80` 及高低两条 `load i64`，消除分裂存储误编译与全部 3 处 `%RSP.entry`。
3. **`O0/cp` (`FUN_cdff -> FUN_9ba6/FUN_a891/FUN_ca71/FUN_9f0f`) 与 `O2/mv` (`FUN_c3b0 -> FUN_c3b0/FUN_6e60/FUN_abc0/FUN_1a3b0`)**：动态 SP 压栈实参全部按真实压栈顺序还原（例如 `FUN_cdff -> FUN_9ba6` 正确传入 4 个真实压栈值，取代原先误传 `notdec_stack.native + 0` 的 `i64 1`；`O2/mv` 递归 `FUN_c3b0` 完整恢复全部 6 个栈形参与调用实参）。
