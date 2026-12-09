# 20261209-10 Coreutils ls/cat/expr/dd 的 intrinsic 与 RCX/RDX/R11/RDI clobber 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：`ls`（O2/O3/Os）、`cat`（Os）、`expr`（Os）、`dd`（O3/Os）中残留的 `RCX`、`RDX`、`R11`、`RDI` `.clobber_read`（大量终结于 `intrinsic` 与 `store`）
- **受影响范围**：主要分布在以下 case（扣除前述公共类后的主要剩余）：
  - `gcc13/Os/cat`：`RCX=5`（`intrinsic=3, store=3`）
  - `gcc13/Os/expr`：`RDX=4`（`intrinsic=4`）
  - `gcc13/O3/dd`：`RDX=4`（`address/control/external/store=4`）
  - `gcc13/Os/dd`：`RCX=10`（`intrinsic=8`）
  - `gcc13/O2/ls`、`O3/ls`、`Os/ls`：`RCX`、`R11`、`RDI`（`intrinsic=7/6/18`）
- **建议分支名**：`fix/ls-cat-expr-dd-clobber-reads`

## 1. 问题现象与关键指标

代表性最小 case `gcc13/Os/cat` 与 `gcc13/Os/expr` 的 `audit.txt`：
```text
# Os/cat
Native register read audit: reads=6 entry=3 range_entry=3 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=3 store=3
  units: RCX=5 RSP=1

# Os/expr
Native register read audit: reads=5 entry=1 range_entry=4 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 intrinsic=4 store=1
  units: RDX=4 RSP=1
```

代表性残留读：
- `Os/cat`：`main:%RCX.clobber_read2327`（`notdec.partial_read.i64.i24(@RCX, 8)`）、`FUN_3c96:%RCX.clobber_read`
- `Os/expr`：`FUN_515b:%RDX.clobber_read1`、`FUN_515b:%RDX.clobber_read`
- `O2/ls`：`main:%RCX.clobber_read4518`、`FUN_8c20:%RDI.clobber_read`
- `O3/dd`：`main:%RDX.clobber_read`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT_CAT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/cat/out.ll
OUT_EXPR=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/Os/expr/out.ll

# 1. 查看审计与追踪
"$TOOL" "$OUT_CAT" --register-read-audit --register-read-trace 'main:%RCX.clobber_read2327'
"$TOOL" "$OUT_EXPR" --register-read-audit --register-read-trace 'FUN_515b:%RDX.clobber_read1'

# 2. 复现增量 lifting
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cat,expr \
  --run-id repro-cat-expr-clobber --jobs 2 --start-stage local-register-ssa
```
