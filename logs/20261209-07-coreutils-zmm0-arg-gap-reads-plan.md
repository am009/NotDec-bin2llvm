# 20261209-07 Coreutils ZMM0.arg.gap_read (offset 32, i32) 残留寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`ZMM0` 寄存器的 `notdec.partial_read.i512.i32(ptr nonnull @ZMM0, i64 32)`（`%ZMM0.arg.gap_read`，终结 sink 为 `control`/`external`/`store`）
- **受影响范围**：`6` 个 case 共 `12` 条 `ZMM0` 读（每 case 均恰好 2 条）：
  - `gcc13/O2/tail`（总 3 读：仅剩 2 条 `ZMM0` + 1 条 `RSP`）
  - `gcc13/Os/tail`（2 条 `ZMM0`）
  - `gcc13/O2/ls`、`gcc13/O3/ls`、`gcc13/Os/ls`（各 2 条 `ZMM0`）
  - `gcc13/O2/sort`（2 条 `ZMM0`）
- **建议分支名**：`fix/zmm0-arg-gap-reads`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O2/tail` 的 `audit.txt`：
```text
Native register read audit: reads=3 entry=1 range_entry=2 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 control=2 external=2 store=3
  units: RSP=1 ZMM0=2
  vararg consumers:
```

代表性残留读：
- `O2/tail`：`FUN_6770:%ZMM0.arg.gap_read`、`FUN_6ca0:%ZMM0.arg.gap_read`（均为 `call i32 @notdec.partial_read.i512.i32(ptr nonnull @ZMM0, i64 32)`）
- `O2/ls`：`FUN_16a50:%ZMM0.arg.gap_read`、`FUN_b590:%ZMM0.arg.gap_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/tail/out.ll

# 1. 查看审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 ZMM0 残留读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6770:%ZMM0.arg.gap_read'
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6ca0:%ZMM0.arg.gap_read'

# 3. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,Os --cases tail \
  --run-id repro-zmm0-gap --jobs 2 --start-stage local-register-ssa
```
