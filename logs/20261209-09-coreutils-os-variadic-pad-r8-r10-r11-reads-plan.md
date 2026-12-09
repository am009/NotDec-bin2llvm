# 20261209-09 Coreutils -Os dd/printf 大量 R8/R10/R11 store 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`-Os` 编译下 `dd` 与 `printf` 在单一函数中出现对称的 `R8=20 / R10=20 / R11=20`（共 120 条）`store` 终结的 `range_entry` 寄存器读
- **受影响范围**：`2` 个 case 共 `120` 条相关读：
  - `gcc13/Os/dd`：总 71 读中 `R8=20, R10=20, R11=20`（`store=63`）
  - `gcc13/Os/printf`：总 63 读中 `R8=20, R10=20, R11=20`（`store=63`）
- **建议分支名**：`fix/os-variadic-pad-r8-r10-r11`

## 1. 问题现象与关键指标

`gcc13/Os/printf` 的 `audit.txt`：
```text
Native register read audit: reads=63 entry=3 range_entry=60 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=1 store=63
  units: R10=20 R11=20 R8=20 RSP=1 ST0=1 ST1=1
  vararg consumers:
```

代表性残留读（`Os/dd`）：
- `FUN_6f88:%R8.clobber_read1533`、`FUN_6f88:%R10.clobber_read1539`、`FUN_6f88:%R11.clobber_read1545`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/dd/out.ll

# 1. 查看审计与追踪
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_6f88:%R8.clobber_read1533'

# 2. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases dd,printf \
  --run-id repro-os-r8-r10-r11 --jobs 2 --start-stage stack-frame-rewrite
```
