# 20261209-04 Coreutils O2/O3/Os 普遍残留单条 RSP 寄存器读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360`（commit `b1dc360`）
- **问题类别**：O2 / O3 / Os 优化等级下几乎所有 coreutils 二进制均普遍残留 1 条（个别 2 条）`RSP` `address` / `store` 寄存器读
- **受影响范围**：`smoke-14` 的 `56` 个 case 中有 `42` 个受影响（总计 `49` 条 `RSP` 读）；其中 `echo`、`basename`、`cut`、`md5sum`、`tr`、`factor`（O2/O3/Os）以及 `dd`（O2）、`tail`（O3）共 **20 个 case** 仅剩这一条 `RSP` 残留读（O0 均为 0）
- **建议分支名**：`fix/coreutils-o2-rsp-entry-read`

## 1. 问题现象与关键指标

代表性最小 case：`gcc13/O2/echo`、`gcc13/O3/echo`、`gcc13/Os/echo`（对应 `O0/echo` 为 `0` 残留读）。

`gcc13/O2/echo` 的 `audit.txt`：
```text
Native register read audit: reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: address=1 store=1
  units: RSP=1
  vararg consumers:
```

`out.ll` 中该残留读位于变参函数 `FUN_4f80` 入口：
- `FUN_4f80:%RSP.entry`（`load i64, ptr @RSP`）

代表性受影响 case（节选）：
- 仅剩 1 条 `RSP` 读即可归零：`echo`, `basename`, `cut`, `md5sum`, `tr`, `factor` 的 O2/O3/Os，以及 `O2/dd`, `O3/tail`
- 叠加其他残留的 case：`cat`, `expr`, `ls`, `printf`, `sort`, `wc`, `tail`, `dd`（O2/O3/Os）

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261209-wave1-gcc13-smoke14-b1dc360/cases/gcc13/O2/echo/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪该 RSP 寄存器读的跨函数 witness 路径
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_4f80:%RSP.entry'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,O3,Os --cases echo \
  --run-id repro-o2-rsp-read --jobs 3 --start-stage stack-frame-rewrite
```

---

## 3. 根因分析与修复规划（由 Reviewer 补充）

（待 Reviewer 调研后在此追加）

## 4. 执行、审计与验收记录（由 Reviewer 补充）

（待 Reviewer 驱动 dsh 执行并验收后在此追加）
