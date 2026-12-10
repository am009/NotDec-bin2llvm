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
