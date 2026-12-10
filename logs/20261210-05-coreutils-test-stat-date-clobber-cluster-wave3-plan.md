# 20261210-05 Coreutils test/[/stat/date 单函数对称 clobber store 簇（O2/O3）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：单个函数内成簇的 `.clobber_read` 残留读，终结 sink 全部为 `store`，kind 多为 `range_entry`，unit 为对称的 caller-saved 寄存器组（`R8/R9/R10/R11/RCX`，O3/test 另含 `RSI`），读数呈 10/15/20/30 等规则倍数
- **受影响范围**：7 个 case 共 731 条读（占全 run 1336 条的 55%）：`O2/[(104)`、`O3/[(126)`、`O2/test`(104)、`O3/test`(126)、`O2/stat`(103)、`O3/stat`(115)、`O2/date`(54，仅 `R10`)。`[` 与 `test` 同源（test.c），四者数值两两相等；同一批 binary 的 O0/Os 均为 0 读。每 case 高度集中于单个函数：`O3/test FUN_4dd0`(115/126)、`O3/stat FUN_9450`(115/115)、`O2/date FUN_66f0`(50/54)。
- **建议分支名**：`fix/test-stat-date-clobber-cluster`

## 1. 问题现象与关键指标

`gcc13/O3/stat` 的 `audit.txt`（全部 115 条读在一个函数、一个 sink）：

```text
Native register read audit: reads=115 entry=0 range_entry=115 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: store=115
  units: R10=20 R11=20 R8=30 R9=30 RCX=15
```

`gcc13/O2/date`：`reads=54 sink store=54, units: R10=54`（单 unit 簇，`FUN_66f0` 占 50）。
`gcc13/O3/test`：`reads=126 entry=9 range_entry=117, sinks: store=126, units: R10=30 R11=20 R8=20 R9=30 RCX=15 RSI=11`。

代表性残留读数值名呈等差序号，如 `FUN_9450:%RCX.clobber_read`、`%RCX.clobber_read216/219`、`%R9.clobber_read222/225`（stat）；`date` 为 `%R10.clobber_read86/355/358/...`。

Dispatcher 代表 trace（只读，未做根因分析）：

```text
$ TOOL O3/stat/out.ll --register-read-audit --register-read-trace 'FUN_9450:%RCX.clobber_read'
FUN_9450:RCX.clobber_read RCX[32:32] kind=range_entry unobserved=false survival=
  [store]
    FUN_9450:<badref>
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O3/stat/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_9450:%RCX.clobber_read'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases stat \
  --run-id repro-clobber-cluster-wave3 --jobs 1 --start-stage stack-frame-rewrite
```
