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
