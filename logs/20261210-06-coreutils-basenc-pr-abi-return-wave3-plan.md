# 20261210-06 Coreutils basenc/pr 的 abi_return 终结残留读（待派发）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：终结 sink 为 `abi_return` 的残留读（全 run 共 9 条，全部落在本类 4 个 case），以 `RDX` 为主，值流向 callee 返回槽
- **受影响范围**：`O2/basenc`(总 5 读，`abi_return=2, store=3`；`RDX=5`)、`O3/basenc`(总 7 读，`abi_return=4, control=1, store=4`；`RDX=5,R10=1,R11=1`)、`Os/basenc`(总 6 读，`abi_return=2, store=4`；`RCX=4,RAX=1,RDX=1`)、`Os/pr`(总 11 读，`abi_return=1, store=10`；`RDX=10,RAX=1`)
- **建议分支名**：`fix/basenc-pr-abi-return`
- **派发状态**：已建档待派发（本批 4 路槽位优先给 `20261210-02..05`，按 Dispatcher 补位规则在任一 Reviewer 结束后启动）

## 1. 问题现象与关键指标

`gcc13/O3/basenc` 的 `audit.txt`：

```text
Native register read audit: reads=7 entry=0 range_entry=7 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: abi_return=4 control=1 store=4
  units: R10=1 R11=1 RDX=5
```

代表性残留读：`O2/basenc` 的 RDX 读分布在 `FUN_52c0`(3)、`FUN_37e0`(1)、`FUN_37c0`(1)。本类以 `abi_return` sink 为界（basenc/pr 中终结于 store/control 的同名读一并观察，但立项指标以 abi_return 9 条清零为准）。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/O3/basenc/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 从 out.ll 残留读（load @RDX / partial_read @RDX）取 FN:%VAL 后追踪：
"$TOOL" "$OUT" --register-read-audit --register-read-trace '<FUNC>:%<VAL>'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases basenc \
  --run-id repro-abi-return-wave3 --jobs 1 --start-stage stack-frame-rewrite
```
