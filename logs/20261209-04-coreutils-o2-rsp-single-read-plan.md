# 20261209-04 Coreutils O2/O3/Os 普遍残留单条 RSP 寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：O2 / O3 / Os 优化等级下几乎所有 coreutils 二进制均普遍残留 1 条（个别 2 条）`RSP` `address` / `store` 寄存器读
- **受影响范围**：`smoke-14` 的 `56` 个 case 中有 `42` 个受影响（总计 `49` 条 `RSP` 读）；其中 `echo`、`basename`、`cut`、`md5sum`、`tr`、`factor`（O2/O3/Os）以及 `dd`（O2）、`tail`（O3）共 **20 个 case** 仅剩这一条 `RSP` 残留读（O0 均为 0）
- **建议分支名**：`fix/coreutils-o2-rsp-entry-read`

## 1. 问题现象与关键指标

代表性最小 case：`gcc13/O2/echo`、`gcc13/O3/echo`、`gcc13/Os/echo`（对应 `O0/echo` 为 `0` 残留读）。

`gcc13/O2/echo` 的 `audit.txt`：
```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 store=1
  units: RSP=1
  vararg consumers:
```

`out.ll` 中该残留读位于变参函数 `FUN_4f80` 入口：
- `FUN_4f80:%RSP.entry`（`load i64, ptr @RSP`）

代表性受影响 case（节选）：
- 仅剩 1 条 `RSP` 读即可归零：`echo`, `basename`, `cut`, `md5sum`, `tr`, `factor` 的 O2/O3/Os，以及 `O2/dd`, `O3/tail`
- 叠加其他残留的 case：`cat`, `expr`, `ls`, `printf`, `sort`, `wc`, `tail`, `dd`（O2/O3/Os）

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/echo/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪该 RSP 寄存器读的跨函数 witness 路径
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_4f80:%RSP.entry'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,O3,Os --cases echo \
  --run-id repro-o2-rsp-read --jobs 3 --start-stage stack-frame-rewrite
```


---

## 3. Reviewer 根因分析与架构判定（2026-12-09）

### 3.1 全量 `smoke-14` 的 49 条 `RSP` 寄存器读精确归类

对 `20261209-wave1-gcc13-smoke14-b1dc360` 全部 56 个 case 扫描 `load .*@RSP` / `partial_read.*@RSP` 并对照 `debug-info/*.debug-carrier` 符号表，49 条 `RSP` 读精确分布如下：

| 符号 | 数量 | 当前 `!notdec.vararg` | 真实语义与根因 |
|---|---:|---|---|
| `version_etc.constprop.0`（O2 12 个） | 12 | `True` | `va_start` 已识别，但 GCC O2 内联了 `version_etc_va` 并把 `va_arg` 循环寄存器提升（`%edx=gp_offset`、`%rcx=RSP_entry+8`、`%r9=save_area`），且双分支 tail-duplicate 各自执行 load；未折成 `va_arg` 导致既残留 `%RSP.entry` 又存在语义 bug（`bb_5030` 读被删空的 `save_area`！） |
| `version_etc.constprop.0`（Os 12 个） | 12 | `False` | 同为内联 `version_etc_va` 寄存器提升循环（共享 join block load）；额外触发 `NativeVarArgRewrite` 的 `GpSaves` 分组同大小平局选错 base（`{RDI@88, RDX@104}` 胜过 `{R8@240, R9@248}`）导致连 `va_start` 也漏识别 |
| `version_etc.constprop.0`（O3 12 个） | 12 | `False` | GCC O3 把 10 次 `va_arg` 循环完全展开：`bb_4ed5` 剥离第 0 次读 `save_area+32` 并直接写 `gp_offset=40`（`bb_4ff0` 写 `gp_offset=48`，`bb_50e0..bb_51dc` 依次读 `RSP_entry+8..64` 并推进 `va_list+8`）；触发 `gp`/`fp` 跨块误配对 + `save.Index < FixedGp` 拒绝 |
| `parse_gnu_standard_options_only.constprop.0`（dd O2/O3/Os） | 3 | `False` | 7 固定参（6 GP + 1 栈参，`fixed_gp=6`，`overflow_arg_area=RSP_entry+16`），0 GP save + 8 XMM save；内联 `version_etc_va`（O2/Os 为寄存器提升循环，O3 为完全展开溢出链）；函数体其他无关 GP spill 阻止进入 `deriveSaveAreaFromXmmSaves`，且无关 `movups` XMM store 导致单一 base 校验失败 |
| `parse_long_options.constprop.0`（expr O2/O3/Os） | 3 | `False` | 6 固定参（`fixed_gp=6`，`overflow_arg_area=RSP_entry+8`），0 GP save + 8 XMM save，内联 `version_etc_va`（O2/O3/Os 均为寄存器提升循环）；与 `dd` 同一漏识别根因 |
| `rpl_fcntl`（sort O2/O3/Os） | 3 | `False` | 标准 `va_start` + `va_arg`（所有 `va_arg` 均通过 `va_list` 读写）；仅因 `bb_aa00` 存在常量折叠后的 `store i32 24, ptr %va_list+0`，与 `bb_a976` 的 `fp_offset=48` 跨块误配对导致整个 `rpl_fcntl` 漏识别（连带给 `sort` 全部调用点引入大量假 `RCX/R8/R9.clobber_read`） |
| 其他 4 条（非本问题范畴，不动） | 4 | `False` | `O2/O3 ls` `abformat_init`（2 条：`lea 0x3f(%rbp)` 循环边界）、`O3 ls` `quotearg_buffer_restyled`（1 条：8 固定参栈参）、`Os wc` `wc_lines_avx2`（1 条：AVX2 `and $-32, %rsp` 栈重对齐） |

**核心结论**：
- **45 / 49** 条（覆盖全部 20 个仅剩单条 `RSP` 读的 case）均归因于 **GCC O2/O3/Os 变参序言与内联/展开 `va_arg` 识别与折叠缺陷**。
- 特别是 `O2/echo` `FUN_4f80` 当前不仅残留 1 条 `%RSP.entry`，而且已经存在**真实语义错误**：`NativeVarArgRewrite` 删除了 `store R8 -> save_area+32`、`store R9 -> save_area+40`，但 `bb_5030` 仍直接 `load inttoptr(ptrtoint(save_area) + %edx)`（读未初始化内存）。把寄存器提升/展开的 `va_arg` 完整折回 `va_arg ptr %ap, T` 后，**语义回归 100% 正确**，且 `%RSP.entry` 自然归零。

### 3.2 精确代码根因（文件与行号）

1. **`lib/passes/vararg/NativeVarArgRewrite.cpp:540-556`**（跨块 `gp`/`fp` 误配对）：
   `analyzeFunction` 匹配 `(gp_offset, fp_offset=48)` 相邻 `i32` store 时未检查 `gp.Store->getParent() == fp.Store->getParent()`，导致后续基本块里 `va_arg` 推进写（如 `rpl_fcntl` `bb_aa00` 的 `store i32 24`、`O3/echo` `bb_4ff0` 的 `store i32 48`）与 `va_start` 块的 `fp_offset=48` 交叉配对并触发 `fixedGp` 冲突拒识。
2. **`lib/passes/vararg/NativeVarArgRewrite.cpp:369-516`**（保存区 base 选择与 0-GP-save 退路）：
   - `analyzeFunction` 在尚未结合 `XmmSaves`/`AL` 守卫验证前，仅按 `GpSaves` 分组大小贪心选唯一 `best`，且同大小时按最低 offset 决胜（`Os/echo` 的无关 `{RDI@88, RDX@104}` 击败真正的 `{R8@240, R9@248}`）；
   - 函数体只要存在任意无关 GP spill（`dd`/`expr` 的 `RCX@104`/`RCX@40`/`R8@40`），`best->empty()` 为假，永远不会进入 `deriveSaveAreaFromXmmSaves`；且 `deriveSaveAreaFromXmmSaves` 要求全函数所有 128-bit ZMM store 共用同一 base，遇到无关 `movups` 清零栈数组即直接返回 `false`。
3. **`lib/passes/vararg/NativeVarArgRewrite.cpp:620-626` 与 `applyPlan`**：
   GCC O3 对 `version_etc_va` 完全展开并剥离第 0 次 GP `va_arg`（`O3/echo` `bb_4ed5` 直接 `load save_area+32` 并把 `gp_offset` 初始化为 `40 = 8*(firstIdx+1)`，`bb_4ff0` 直接 `load save_area+40` 并写 `gp_offset=48`）。需要在 `NativeVarArgRewrite` 阶段严格校验并原子地把这些直接读 `save_area` 的剥离 GP `va_arg` 替换为 `va_arg ptr %ap, T`（绝不能在删除 `GpSaves` 后留下未初始化 `alloca` load 被 `InstCombine` 折成 `poison`）。
4. **`lib/passes/vararg/NativeVarArgRewrite.cpp:1247-1668` 与 `lib/passes/register/NativeLocalRegisterSSA.cpp:850-855`**：
   - `foldManualVaArgSequences` 仅在旧 `NativeRegisterElimination.cpp:428` 被调用，默认三阶段主路径 `NativeLocalRegisterSSA` 从未调用它；
   - `foldManualVaArgSequences` 当前只支持从 `ap` 内存现读 `gp_offset`/`overflow_arg_area` 的标准菱形，尚未覆盖：
     - **形态 B（GCC O2/Os 寄存器提升 `va_arg` 循环）**：头块 `gp_phi`（初值 `8*FixedGp`）与 `ovf_phi`（初值 `EntrySP + K`，`K >= 8 && K % 8 == 0`），比较 `gp_phi < 48`（或 `gp_phi > 47`，含 `InstCombine` 窄化后的 `i8`），支持共享 join load（含 range-split PHI 拼装地址）和双分支 tail-duplicated load 两种布局，同时清理循环出口对 `%ap+0` / `%ap+8` 的延迟写回 store；
     - **形态 C（GCC O3 完全展开的溢出 `va_arg` 线性链）**：在 `gp_offset` 已达 48（即 `6 - FixedGp` 次前置 GP `va_arg` 已执行）的单前驱链上，每步读 `EntrySP + (base + 8*i)` 并写 `EntrySP + (base + 8*(i+1))` 到 `%ap+8`（含 `FixedGp == 6` 时 `va_start` 块内剥离的第 0 步，此时其 `%ap+8` 写已被 `va_start` 改写删掉），整体替换为顺序 `va_arg ptr %ap, T` 并删除推进写。
   - 接入时机：放在 `NativeLocalRegisterSSA.cpp` 的 `runLocalSimplification(module)` 之后（`retypeVarArgFunctions` 已将函数改为 `(...)`，局部 SSA + `InstCombine` 已把寄存器 PHI 与 `EntrySP + K` 化简干净，且此时 `NativeRegisterDemandAnalysis` 与 `appendInternalStackParams` 尚未运行，避免把展开的变参栈槽误当固定栈形参）。

### 3.3 架构影响判定（对应 `workflow/Reviewer.md` 阶段 D）

- **不涉及 `Arch2.md` 分析阶段增减**：所有改动均落在已有 `NativeVarArgRewrite`（含其已有声明的 Stage 2 `foldManualVaArgSequences`）以及 `NativeLocalRegisterSSA` 既有变参恢复步骤内，不新增/删除任何 pipeline stage 或分析阶段。属于**情况 1（纯 Bug 修复）**。

---

## 4. 修复规划与工单拆分

### 允许修改的文件白名单
- `lib/passes/vararg/NativeVarArgRewrite.cpp`
- `lib/passes/register/NativeLocalRegisterSSA.cpp`（仅 `runLocalSimplification` 后调用 `foldManualVaArgSequences` 及增量 `runLocalSimplification`）
- `tests/native_register_vararg_test.cpp`

### Soundness 护栏（必须逐条满足）
1. **严格遵循 `docs/MatchingCompiler.md` “要么完整命中、要么整体放弃，绝不半改”**：
   - 任何时候只要存在无法归属的 `save_area` 直接 load、或 `ovf_phi` 逃逸到非 `va_arg`/非 `%ap+8` 写回的用途、或 `gp_offset` 计数与 `FixedGp` 不一致，一律保守跳过，绝不半改。
2. **禁止产生未初始化 `save_area` 读**：
   - 剥离 GP 读（`O3/echo` `bb_4ed5`/`bb_4ff0`）必须在 `NativeVarArgRewrite::applyPlan` 删除 `GpSaves` 的同一原子步骤内替换为 `va_arg ptr %ap, T`（且 `llvm.va_start` 必须插在第一条剥离 `va_arg` 之前），防止下游 `InstCombine` 把 `load alloca` 折成 `poison`。
3. **禁止破坏多 `va_start` 与冲突拒绝单测**：
   - `gp.Store->getParent() == fp.Store->getParent()` 后，同块或跨块多个合法 `va_start` 仍正常识别，不同 `gp_offset` 仍拒绝；仅当单窗口 `va_list` 且满足严格剥离 GP 条件时才允许 `gp_offset == 8*(firstIdx+1)`。
4. **验证底线**：所有改动必须通过 `native_register_vararg_test` + 新增正/负例单测 + LLVM 22 `llvm-as` & `opt -passes=verify` + 真实 coreutils 样本 IR 语义抽检。

### 工单拆分（共 2 个聚焦工单，顺序执行）

- **工单 T1（变参序言识别修复：`NativeVarArgRewrite`）**
  - 修复 `gp`/`fp` 必须同基本块配对（修复 `rpl_fcntl` 等）；
  - 重构保存区候选 `(Frame, Base)` 枚举：联合 `gpGroups` 与 `xmmGroups`（按 `(Frame, offset - 48 - 16*idx)` 分组，跳过无关 `movups`），逐候选执行完整校验（含 `0-GP-save` 时 `[B, B+48)` 无写入检查），择优命中（修复 `Os/*` `version_etc` 与 `dd`/`expr`）；
  - 支持单窗口剥离 GP `va_arg` 识别与原子改写（修复 `O3/*` `version_etc` 的 `bb_4ed5`/`bb_4ff0`）；
  - 在 `tests/native_register_vararg_test.cpp` 新增对应正/负例单测并跑通 `native_register_vararg_test`。

- **工单 T2（内联/展开 `va_arg` 折叠与三阶段接线：`foldManualVaArgSequences` + `NativeLocalRegisterSSA`）**
  - 在 `NativeVarArgRewrite.cpp` 扩展 `foldManualVaArgSequences`：
    1) 支持形态 B（GCC O2/Os 寄存器提升 `va_arg` 循环：共享 join load 含 range-split PHI 拼装地址 + 双分支 tail-duplicated load + 延迟写回 store 清理）；
    2) 支持形态 C（GCC O3 完全展开的溢出 `va_arg` 线性链，含 `FixedGp == 6` 时 `va_start` 块剥离第 0 步与必要时将 `va_start` 上提到第 0 步前）；
  - 在 `NativeLocalRegisterSSA.cpp:850-855`（`runLocalSimplification` 后、`options.RunPreNormalization && options.EnableVarArgRecovery` 时）调用 `foldManualVaArgSequences(module)`，若折叠数 > 0 则再跑一次 `runLocalSimplification(module)`；
  - 在 `tests/native_register_vararg_test.cpp` 新增形态 B（共享 join + tail-duplicated + 负例逃逸拒绝）与形态 C（展开溢出链 + `FixedGp=6` 剥离第 0 步 + 负例非连续/不完整拒绝）单测并跑通。


---

## 5. 实施摘要与验收记录（2026-12-09）

### 5.1 改动文件摘要

全部 C++ 与测试修改均在独立 worktree `NotDec-bin2llvm3`（分支 `fix/coreutils-o2-rsp-entry-read`）内通过 `dsh` 完成并经 Reviewer 二次审计：

1. **`lib/passes/vararg/NativeVarArgRewrite.cpp`**：
   - **T1（变参序言识别修复）**：
     - 同块 `(gp_offset, fp_offset=48)` 配对过滤（`gp.Store->getParent() == fp.Store->getParent()`），修复 `rpl_fcntl` 等因后续块常量折叠 `gp_offset` 推进写跨块误配导致的漏识别；
     - 重构保存区候选评估：按 `(Frame, Base)` 联合收集有效 GP 组与有效 XMM 组（`size >= 2`，跳过无关 `movups`），逐候选执行完整校验（含 `0-GP-save` 时 `[B, B+48)` 无写校验），按 `(GpSaves + XmmSaves)` 择优，修复 `Os/*` `version_etc` 与 `dd`/`expr`（`fixed_gp=6`）；
     - 新增 `tryMatchPeeledGpVaArgs` 与 `applyPlan` 原子替换：严格校验单窗口 GCC `-O3` 剥离 GP `va_arg` 链（含空槽立即 `break` 与全保存区直读完整性护栏），将 `va_start` 插在首条剥离读之前并原子替换为 `va_arg`，杜绝下游 `InstCombine` 将未初始化 `save_area` load 折成 `poison`。
   - **T2 / T2b / T2d（内联/展开 `va_arg` 折叠）**：
     - 扩展 `foldManualVaArgSequences`（移除多余 `hasLocalLinkage()` 限制），新增：
       - **形态 B（`foldRegisterPromotedVaArgLoops`）**：支持 GCC O2/Os 寄存器提升 `va_arg` 循环，覆盖共享 join load（含 range-split 地址 PHI 拼装）、双分支 tail-duplicated load、`va_list+16` 重载 `reg_save_area`（`O2/Os dd`）、range-split `gp_offset` / `ovf` 循环通道（`Os/*` `version_etc`、`Os/dd`、`Os/expr`）、以及循环出口 PHI 直接汇合 `(gpPhi, gpNext)` / `(ovfPhi, ovfNext)` 的延迟写回清理与闭合死 PHI 子图删除；
       - **形态 C（`foldUnrolledOverflowVaArgChains`）**：支持 GCC O3 完全展开的溢出 `va_arg` 线性单前驱链（含 C1 `O3/echo` 与 C2 `O3/dd` `va_start` 块剥离第 0 步及 `va_start` 上移）与全函数 `EntrySP` load 完整性护栏。
2. **`lib/passes/register/NativeLocalRegisterSSA.cpp`**：
   - 在 `runLocalSimplification(module)` 之后（`options.RunPreNormalization && options.EnableVarArgRecovery` 时）调用 `foldManualVaArgSequences(module)`，折叠数 > 0 时追加一轮 `runLocalSimplification(module)`，使展开/提升的 `va_arg` 在 `NativeRegisterDemandAnalysis` 与 `appendInternalStackParams` 之前即完成折叠与死 `@RSP` 清理。
3. **`tests/native_register_vararg_test.cpp`**：
   - 新增 14 个正/负例聚焦单测（覆盖跨块 `gp_offset` 推进、XMM 对齐保存区选优、0-GP-save 含无关 spill/XMM store、O3 剥离 GP `va_arg` 及未归属读负例、形态 B 共享 join / tail-duplicated / 出口 PHI 直连 `next` / `va_list+16` 重载 / 双拆分计数器 / 逃逸负例、形态 C1 / C2 剥离第 0 步 / 链外读负例）。

### 5.2 单元测试与回归验证

- `native_register_vararg_test`：退出码 `0`（全部既有 + 新增 14 个单测通过）
- `native_register_localssa_test`：退出码 `0`
- `native_register_demand_test`：退出码 `0`
- `native_register_interface_test`：退出码 `0`
- `fortune-x86_64`：LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=0`（0 回归）
- `fortune-i386`：LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`reads=11`（0 回归）

### 5.3 Coreutils `smoke-14` 全量 56 case 对比验收

基准对比：`20261209-wave1-gcc13-smoke14-b1dc360` vs `verify-rsp-entry-read-final`（`--start-stage stack-frame-rewrite`）：

| 指标 | 修复前 | 修复后 | 变化 |
|---|---:|---:|---:|
| 通过 LLVM 22 verify 的 case | 56 / 56 | 56 / 56 | 0 退化，`unknown=0`, `poison=0` |
| 全部 56 case 总寄存器读 | 434 | 249 | **-185** |
| 全部 56 case `RSP` 寄存器读 | 49 | 4 | **-45（45/45 变参 `RSP` 读 100% 清零）** |
| 零残余读 case 数 | 11 / 56 | 35 / 56 | **+24** |
| 回归 case 数 | — | 0 | 无任何指标退化 |

代表性 case 前后对比：
- `O2/echo`, `O3/echo`, `Os/echo`：`reads 1 -> 0`（`RSP 1 -> 0`）
- `basename`, `cut`, `md5sum`, `tr`, `factor`（O2/O3/Os 全部 15 case）：`reads 1 -> 0`（`RSP 1 -> 0`）
- `O2/dd`：`reads 1 -> 0`（`RSP 1 -> 0`）；`O3/dd`：`reads 5 -> 4`（`RSP 1 -> 0`）；`Os/dd`：`RSP 1 -> 0`
- `O2/expr`, `O3/expr`：`reads 1 -> 0`；`Os/expr`：`RSP 1 -> 0`
- `O2/sort`：`reads 56 -> 5`（`RSP 2 -> 0`）；`O3/sort`：`reads 52 -> 2`（`RSP 2 -> 0`）；`Os/sort`：`reads 50 -> 5`（`RSP 2 -> 0`）
- `O3/tail`：`reads 1 -> 0`（`RSP 1 -> 0`）
- 剩余 4 条非变参 `RSP` 读（均在任务边界外）：`O2/O3 ls` `abformat_init`（2 条）、`O3 ls` `quotearg_buffer_restyled`（1 条）、`Os wc` `wc_lines_avx2`（1 条）。

### 5.4 真实 IR 语义抽检结论

- **`O2/echo` `FUN_4f80`**：已修正原有语义缺陷（不再读已被删空的 `save_area` 栈槽，也不再读 `%RSP.entry`），`bb_5030` 与 `bb_505d` 均忠实执行 `va_arg ptr %notdec_stack.native.ptr18, i64`，延迟写回 store 与死溢出链全部清理干净。
- **`Os/echo` `FUN_4016` & `O2/dd` `FUN_8230`**：循环直接还原为单基本块 `va_arg ptr %ap, i64` -> `store authors[i]` -> `icmp eq 0`，与原始 C 源码 `version_etc_va` 循环逐语句等价。
- **`O3/echo` `FUN_4e80` & `O3/dd` `FUN_8e10`**：不再误生成固定 `%"stack+8.arg"`/`%"stack+16.arg"`，完整还原为变参签名 `(...)` + `llvm.va_start` + 10 条顺序 `va_arg ptr %ap, i64`，零 `%RSP.entry`。
- **`O2/sort` `FUN_a920`（`rpl_fcntl`）**：正确恢复为 `define internal i32 @FUN_a920(i64 %RDI.arg, i64 %RSI.arg, ...)` + `llvm.va_start`，所有 6 个调用点同步摆脱伪造的 `RCX`/`R8`/`R9` clobber 读实参。
