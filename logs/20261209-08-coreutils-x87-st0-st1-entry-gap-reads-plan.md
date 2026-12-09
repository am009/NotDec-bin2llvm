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
