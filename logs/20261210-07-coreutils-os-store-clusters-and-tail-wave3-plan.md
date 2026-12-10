# 20261210-07 Coreutils Os store 簇（ls/mv/install/ln）与 1–2 读小尾（待派发）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：`-Os` 下终结 sink 为 `store` 的残留寄存器读，两档形态：(a) 中等簇——`ls/dir/vdir`(同源) 各 20 读（`R11=15,RDI=2,R9=2,RBX=1`，与 wave2 smoke 结果一致，为未清的存量类）、`mv`(38，`RDI=19`、`FUN_9405` 占 12)、`install`(62，`R8=34,RDI=21`、`FUN_108e2/FUN_7d23` 集中）、`ln`(24，`RDX=19`）；(b) 1–2 读小尾——大量 binary 的 Os case 仅剩 1–2 条，如 `cat/dd`(RCX×2)、`tail`(R9×2)、`sort`(RSI×1)、`wc`(2)、`b2sum/cksum/split`(各 2，O2/O3/Os 多档同形）、`chcon/chgrp/chmod`(R9×2)、`groups/tac/chown`(各 1)、`head/id/mktemp/sum`(各 2)
- **受影响范围**：Os 共 37 个非零 case（388 读）中的绝大部分（扣除 `numfmt` 106 读单列观察）；`ls` 族在 O2/O3 也各有 6 读（`RDI` 为主）
- **建议分支名**：`fix/os-store-clusters-wave3`
- **派发状态**：已建档待派发（本批槽位优先给 `20261210-02..05`，按 Dispatcher 补位规则在任一 Reviewer 结束后启动；与 `20261210-05` 同为 store sink 簇，派发前由 Dispatcher 按补位时序决定是否先行，避免两路同攻同一 pass）
- **与既有日志关系**：`ls` 的 Os R11 簇与 wave1 `20261209-10`（ls/cat/expr/dd clobber/intrinsic）同源存量，wave2→wave3 读数未变；本类立项时以 wave3 审计为准重新核对，不要直接沿用旧日志结论。

## 1. 问题现象与关键指标

`gcc13/Os/ls` 的 `audit.txt`：

```text
Native register read audit: reads=20 entry=14 range_entry=6 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: store=20
  units: R11=15 R9=2 RBX=1 RDI=2
```

`gcc13/Os/install`：`reads=62, sinks: address=4 external=1 store=59, units: R13=1 R14=2 R8=34 RDI=21 RSP=4`。
`gcc13/Os/mv`：`reads=38, units` 以 `RDI=19` 为首。`gcc13/Os/numfmt` 另有全 run 唯一的 12 条 `unobserved`（R8，`FUN_6024 x3 / main x4` 等），一并在本类名下观察、是否同根由 Reviewer 判断。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/Os/ls/out.ll

# 1. 查看终结 sink / unit 审计（ls/mv/install 三个代表各跑一次）
"$TOOL" "$OUT" --register-read-audit

# 2. 从 out.ll 残留读取 FN:%VAL 后追踪（路径含跨函数链时用 trace，勿逐条盲追）：
"$TOOL" "$OUT" --register-read-audit --register-read-trace '<FUNC>:%<VAL>'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases ls,mv,install \
  --run-id repro-os-store-wave3 --jobs 1 --start-stage stack-frame-rewrite
```
