# 20261210-04 Coreutils unknown 外部调用残留（numfmt i80 / cksum i64）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases；全 run `unknown_calls=9` 全部落在本类）
- **问题类别**：最终 IR 中仍有 `call @notdec.unknown.*` 占位调用（寄存器值未被接口值/寄存器读承载、直接落 unknown），与残留寄存器读计数口径不同但同属值来源未闭合
- **受影响范围**：4 个 case 共 9 次 unknown 调用：`O0/cksum`(2 次 `unknown.i64`，`reads_total=0`)、`O2/numfmt`(2 次 `unknown.i80`)、`O3/numfmt`(2 次 `unknown.i80`)、`Os/numfmt`(3 次 `unknown.i80`)。注：`Os/numfmt` 同时有 106 条寄存器读与 12 条 `unobserved` R8 读，与本类同 binary 共现，但本类只登记 unknown 调用本身，其余读另行归类（见 `20261210-07` 待派发日志中 numfmt 部分）；Reviewer 若发现同根可一并说明。
- **建议分支名**：`fix/unknown-numfmt-cksum-wave3`

## 1. 问题现象与关键指标

`out.ll` 中的 unknown 调用点（Dispatcher 只读抽取）：

```text
# Os/numfmt（FUN_6024）
%register_1120_10_in = call i80 @notdec.unknown.i80()
%register_1130_10_in = call i80 @notdec.unknown.i80()
%register_1120_10_in2107 = call i80 @notdec.unknown.i80()

# O2/numfmt 同函数形态（FUN_6024 两次）；O3/numfmt 同

# O0/cksum（FUN_1c445；该 case reads_total=0）
%unique_7500_8_in = call i64 @notdec.unknown.i64()
%unique_7500_8_in152 = call i64 @notdec.unknown.i64()
```

`summary.tsv` 对应行：`gcc13/O0/cksum unknown_calls=2 reads_total=0`、`gcc13/O2/numfmt unknown_calls=2`、`gcc13/O3/numfmt unknown_calls=2`、`gcc13/Os/numfmt unknown_calls=3`；全 run 其余 424 cases `unknown_calls=0`。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/Os/numfmt/out.ll

# 1. 审计总览（unknown 不在 audit 计数内，需配合下行 grep）
"$TOOL" "$OUT" --register-read-audit
grep -n "notdec.unknown" "$OUT"

# 2. 复现单 case（cksum 为最小例：仅 unknown、无寄存器读）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O0 --cases cksum \
  --run-id repro-unknown-wave3 --jobs 1 --start-stage stack-frame-rewrite
grep -n "notdec.unknown" /sn640/NotDec-bin2llvm-Bench/runs/repro-unknown-wave3/cases/gcc13/O0/cksum/out.ll
```
