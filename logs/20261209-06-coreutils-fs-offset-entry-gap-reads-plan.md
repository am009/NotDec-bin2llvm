# 20261209-06 Coreutils FS_OFFSET.entry.gap_read 残留寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`FS_OFFSET` 寄存器的 `entry.gap_read`（终结 sink 为 `address`）在多个优化等级残留
- **受影响范围**：`6` 个 case 共 `7` 条 `FS_OFFSET` 读：
  - `gcc13/O0/wc`（仅剩 1 条 `FS_OFFSET` 读，清零即可达到 0 读）
  - `gcc13/O2/wc`、`gcc13/O3/wc`、`gcc13/Os/wc`（各 1 条 `FS_OFFSET`）
  - `gcc13/O0/printf`（2 条 `FS_OFFSET`）
  - `gcc13/O2/sort`（1 条 `FS_OFFSET`）
- **建议分支名**：`fix/fs-offset-entry-gap-reads`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O0/wc` 的 `audit.txt`：
```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1
  units: FS_OFFSET=1
  vararg consumers:
```

代表性残留读：
- `O0/wc`：`FUN_bc5e:%FS_OFFSET.entry.gap_read`（`load i64, ptr @FS_OFFSET`）
- `O0/printf`：`FUN_30e8:%FS_OFFSET.entry.gap_read`、`FUN_4625:%FS_OFFSET.entry.gap_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O0/wc/out.ll

# 1. 查看审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 FS_OFFSET 残留读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_bc5e:%FS_OFFSET.entry.gap_read'

# 3. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0,O2,O3,Os --cases wc \
  --run-id repro-fs-offset --jobs 4 --start-stage stack-frame-rewrite
```
