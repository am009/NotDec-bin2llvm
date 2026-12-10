# 20261210-02 Coreutils FS_OFFSET.entry.gap_read 残留（wave3 全量新 binary）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：`%FS_OFFSET.entry.gap_read = load i64, ptr @FS_OFFSET` 单条残留，终结 sink 为 `address`，kind=`entry`
- **受影响范围**：12 个 case 各恰好 1 条 `FS_OFFSET` 读（共 12 条）：`O0/comm`(sole)、`O2/comm`(sole)、`O2/du`、`O2/who`、`O3/comm`(sole)、`O3/du`(sole)、`O3/tsort`(sole)、`O3/who`(sole)、`Os/comm`(sole)、`Os/du`、`Os/tsort`、`Os/who`；其中 7 个 case 仅剩此 1 条读。注：wave1 的 `20261209-06` 同类日志针对 smoke-14 的 wc/printf，wave3 中 wc/printf 已无 FS_OFFSET 残留，本类为新 binary 上同症状再现（与旧类是否同根由 Reviewer trace 判断）。
- **建议分支名**：`fix/fs-offset-entry-gap-wave3`

## 1. 问题现象与关键指标

最小代表性 case `gcc13/O0/comm` 的 `audit.txt`：

```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1
  units: FS_OFFSET=1
```

Dispatcher 代表 trace（只读，未做根因分析）：

```text
$ TOOL O0/comm/out.ll --register-read-audit --register-read-trace 'FUN_303c:%FS_OFFSET.entry.gap_read'
FUN_303c:FS_OFFSET.entry.gap_read FS_OFFSET[0:64] kind=entry unobserved=false survival=
  [address]
    FUN_303c:unique_6b00_826
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O0/comm/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_303c:%FS_OFFSET.entry.gap_read'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0 --cases comm \
  --run-id repro-fs-offset-wave3 --jobs 1 --start-stage stack-frame-rewrite
```
