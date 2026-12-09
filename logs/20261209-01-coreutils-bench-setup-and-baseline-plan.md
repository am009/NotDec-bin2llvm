# 20261209-01 Coreutils 基准目录搭建与首轮 Lifting 基线排查计划

## 0. 用户原始 Prompt 与确认结论

> 当前的时间非常紧迫，接下来基于coreutils去进一步测试和修复我们的lifting吧。我记得那边/sn640/NotDec-Exp/Bench2 里面有各种优化等级的coreutils二进制。那边现在太乱了，现在重新创建一个文件夹在/sn640/NotDec-bin2llvm-Bench吧，然后里面的文件夹结构设计得规范一点，一个文件夹专门放二进制，然后另外一个文件夹专门放运行结果，用于跑和调试怎么样？前面规划的部分就可能不需要并行，等后面先跑个初步的结果出来，发现一些问题之后，就可以并行去修复问题
>
> 只需要分析问题并规划，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。开始每次修复都创建新的单独的log文件。每个任务都最好创建独立的session而不能始终共享session。另外，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。

补充确认与现状核实：
- **数据迁移已核实**：`/sn640/NotDec-Exp/Bench2/datasets/coreutils/cases/{O0,O1,O2,O3,Os}` 已完成迁移。经核查，每个优化等级下包含 **107 个有效 x86_64 ELF**（GCC 13.3.0 编译，共 535 个 stripped 运行时二进制 + 535 个 unstripped `-g` 调试载体，无缺失；每个目录下额外有一个非 ELF 的 `README.md`，导入脚本必须按 `\x7fELF` 魔数过滤）。
- **编译器与优化等级目标**：目录结构预留 `<compiler>/<opt>` 维度，首轮立即接入已迁移的 `gcc13`（`O0/O1/O2/O3/Os` 全量入库），后续扩展 `clang22`（`O0/O2/O3/Os`）无需改目录规范。
- **首轮基线范围**：采用代表性分层子集 `coreutils-smoke-14`（14 个覆盖不同规模与语义特征的工具 × `O0/O2/O3/Os` = 56 个二进制），快速产出基线指标、LLVM 22 verify 结果与 `--register-read-audit` 终结 sink 分诊报告，并缓存 `.gtirb` 与 stage `.bc` 快照，为后续双 worktree 并行修复提供秒级增量复现底座。
- **dsh 运行环境预检**：本机 `dsh 0.2.2-rc.1` 已预检通过。因 `~/.dsh/profiles/web/cordis.patch.yml` 的 `agent-default-model` 已改为 `commandcode`（`headless` profile 未安装该 adapter），调用 `dsh --profile headless` 时统一叠加 `/tmp/dsh-opencode-patch.yml`（指向已配置 `OPENCODE_GO_API_KEY` 的 `opencode-go / deepseek-v4.1-flash`），配合 `env -u LD_PRELOAD`。

---

## 1. `/sn640/NotDec-bin2llvm-Bench` 规范目录结构设计

核心原则：**运行时输入二进制与调试载体物理隔离、运行结果按 `<run_id>` 独立归档且可追溯、GTIRB 与 stage `.bc` 快照可跨轮次复用、支持多编译器与多优化等级矩阵扩展**。

```text
/sn640/NotDec-bin2llvm-Bench/
├── README.md                                  # 目录规范、常用命令速查、指标口径说明
├── binaries/                                  # [只放运行时输入二进制：严格 stripped，零 .debug_*/.symtab]
│   └── coreutils/
│       ├── manifest.tsv                       # case_id, compiler, opt, name, arch, size_bytes, sha256, binary_path, debug_path
│       ├── gcc13/
│       │   ├── O0/<name>                      # 107 个 stripped ELF（不含 README.md）
│       │   ├── O1/<name>                      # 107 个 stripped ELF
│       │   ├── O2/<name>                      # 107 个 stripped ELF
│       │   ├── O3/<name>                      # 107 个 stripped ELF
│       │   └── Os/<name>                      # 107 个 stripped ELF
│       └── clang22/                           # [后续扩展 T3] O0/O2/O3/Os
├── debug-info/                                # [仅调试/语义核对用：unstripped -g 载体，严禁作为 lifter 输入]
│   └── coreutils/
│       └── gcc13/{O0,O1,O2,O3,Os}/<name>.debug-carrier
├── configs/                                   # 固定子集清单、pipeline 配置、可选语义 hints
│   ├── coreutils-smoke-14.txt                 # 14 个代表性工具分层子集
│   └── default-pipeline.json                  # 冻结的默认三阶段 pipeline 配置
├── scripts/                                   # 规范化工具脚本（均支持 --help）
│   ├── ingest_coreutils_from_bench2.py        # 从 Bench2 拷贝/校验 ELF、强制零 debug/symtab 检查、生成 manifest.tsv
│   ├── run_coreutils_bench.py                 # 并行跑 ddisasm(缓存) + notdec-native-llvm + llvm-as/opt verify + register-read-audit
│   └── summarize_run.py                       # 聚合指标与终结 sink，输出 summary.md / summary.tsv / triage.json
├── snapshots/                                 # [跨轮次增量调试缓存：对齐 DEBUG.md §2.1.1]
│   └── coreutils/gcc13/<opt>/<name>/
│       ├── <name>.gtirb
│       └── stages/                            # 000-instcombine-after.bc, 001-stack-frame-rewrite-after.bc, 002-local-register-ssa-after.bc ...
└── runs/                                      # [所有运行结果与调试产物]
    ├── latest -> <run_id>
    └── <run_id>/                              # 例：20261209-baseline-gcc13-smoke14-a80f8ee
        ├── run_meta.json                      # git commit, tool binary mtime/sha256, CLI 参数, 并发度, 超时
        ├── summary.md                         # 人类可读汇总（通过率、verify、unknown、poison、reads、Top 终结 sink、按 opt 对比）
        ├── summary.tsv                        # 每 case 一行完整指标表
        ├── triage.json                        # 按错误类型 / unknown reason / terminal sink 聚合的根因分组
        └── cases/
            └── gcc13/<opt>/<name>/
                ├── out.ll                     # 最终 LLVM IR
                ├── metrics.json               # --metrics-json 原始输出
                ├── audit.txt                  # --register-read-audit 完整输出
                ├── verify.log                 # LLVM 22 llvm-as + opt -passes=verify 日志
                ├── lift.stderr                # notdec-native-llvm stderr（含 --register-ssa-summary）
                └── status.json                # exit_code, wall_sec, max_rss_kb, verify_ok, error_class
```

### 1.1 代表性分层子集 `configs/coreutils-smoke-14.txt`

共 14 个工具，覆盖小/中/大三种二进制规模与典型代码特征（`O0/O2/O3/Os` 四档合计 **56 个二进制**）：

| 规模层 | 工具 | O2 大小 | 覆盖语义与编译器模式 |
|---|---|---:|---|
| 小 | `echo` | 35 KB | 基础 argv 循环、字符串与简单 stdout |
| 小 | `basename` | 35 KB | 字符串后缀处理与少量控制流 |
| 小 | `cat` | 39 KB | 缓冲 I/O、syscall 包装、选项分支 |
| 小 | `cut` | 39 KB | 范围解析、动态数组与结构体 |
| 小 | `md5sum` | 39 KB | 密集位运算 / 32 位旋转与整数摘要循环 |
| 中 | `expr` | 43 KB | 递归下降解析、GMP/大整数、复杂控制流 |
| 中 | `tr` | 47 KB | 查表、字符类、`switch`/字节窄化模式 |
| 中 | `printf` | 55 KB | 变参格式化、浮点（XMM/x87）、复杂解析 |
| 中 | `wc` | 55 KB | 向量化/快路径循环、多字节与 64 位计数 |
| 中 | `factor` | 64 KB | 128 位乘除算术、素数表与整数循环 |
| 中 | `tail` | 64 KB | 结构体数组、inotify/轮询、多处变参报错 |
| 中 | `dd` | 72 KB | 信号处理、标志位表、复杂 switch 与位域 |
| 大 | `sort` | 105 KB | 密集间接函数指针（比较器）、多线程、复杂结构体 |
| 大 | `ls` | 142 KB | coreutils 最大体量，丰富结构体、qsort 间接调用、变参格式化 |

---

## 2. 分解工单规划（前期串行，出基线后转双 worktree 并行修 bug）

| 工单 | 执行阶段 | 修改范围（严格边界） | 独立 dsh 日志前缀 | 验收标准 |
|---|---|---|---|---|
| **T1：目录搭建、GCC 13 导入校验与基准脚本编写** | 串行第 1 步 | 仅新建 `/sn640/NotDec-bin2llvm-Bench/**`；禁止修改 `/sn640/NotDec/external/NotDec-bin2llvm` 内源码 | `/tmp/dsh-20261209-01-t1.*` | 535/535 运行时 ELF 通过零 `.debug_*`/`.symtab` 校验；`O2/echo` 单测端到端跑通并产出合法 `summary.md`、`triage.json`、LLVM 22 verify 通过 |
| **T2：运行 GCC 13 smoke-14（56 例）首轮基线与分诊** | 串行第 2 步（T1 审计通过后） | 仅写 `/sn640/NotDec-bin2llvm-Bench/{snapshots,runs}/**` | `/tmp/dsh-20261209-01-t2.*` | 56 例全部完成（含失败/超时记录不中断整批），产出 `summary.md`、`summary.tsv`、`triage.json` 与全套 `.gtirb`/stage `.bc` 快照 |
| **T3（后续）：Clang 22 coreutils 构建（O0/O2/O3/Os）** | 视 T2 结论与优先级安排 | `/sn640/NotDec-bin2llvm-Bench/{binaries,debug-info}/coreutils/clang22/**` | 独立新 session | 从 GNU coreutils 源码用 `/sn640/NotDec/llvm-22.1.0.obj/bin/clang` 编译并按同样规范入库 |
| **后续 Bug 修复工单** | T2 根因审计后并行拆分 | 每个独立根因单开新 `logs/YYYYMMDD-NN-*.md` 计划文件，采用双 worktree（主 `NotDec-bin2llvm` + 副 `NotDec-bin2llvm2`）并行推进 | 每单独立 session | 遵循 AGENTS.md 分级验收（小单测 → 快照增量验证 → 里程碑回归） |

---

## 3. 工单详细规格

### 3.1 工单 T1：搭建 `/sn640/NotDec-bin2llvm-Bench` 与基准脚本

- **目标**：建立干净规范的 `/sn640/NotDec-bin2llvm-Bench`，完成 GCC 13 coreutils 全部 5 档（535 ELF）的导入与卫生校验，并交付可复用、支持快照增量重跑的批量运行与分诊汇总脚本。
- **固定工具路径（严禁使用系统 `llvm-as`/`opt`）**：
  - `notdec-native-llvm`：`/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm`
  - `ddisasm`：`/usr/local/bin/ddisasm`
  - LLVM 22 `llvm-as`：`/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as`
  - LLVM 22 `opt`：`/sn640/NotDec/llvm-22.1.0.obj/bin/opt`
- **具体要求**：
  1. `scripts/ingest_coreutils_from_bench2.py`：
     - 源目录：`/sn640/NotDec-Exp/Bench2/datasets/coreutils/cases`；
     - 遍历 `O0, O1, O2, O3, Os`，逐 case 检查 `<case>/binary/<case>.stripped` 存在且文件前 4 字节为 `\x7fELF`（自动跳过 `README.md` 等非 ELF）；
     - 拷贝（`shutil.copy2`）运行时二进制至 `binaries/coreutils/gcc13/<opt>/<name>`（注意正确处理文件名 `[`），拷贝 unstripped `<case>/binary/<case>` 至 `debug-info/coreutils/gcc13/<opt>/<name>.debug-carrier`；
     - 调用 `readelf -S` 对每个运行时二进制强制校验 `.debug_` 段数 == 0 且 `.symtab` 段数 == 0，任一违规直接报错退出非零；
     - 写出 `binaries/coreutils/manifest.tsv`（列：`case_id`, `compiler`, `opt`, `name`, `arch`, `size_bytes`, `sha256`, `binary_path`, `debug_path`）。
  2. `configs/coreutils-smoke-14.txt` 与 `configs/default-pipeline.json`：
     - 写入上述 14 个工具名（每行一个）；
     - 导出 `notdec-native-llvm --print-config > configs/default-pipeline.json`。
  3. `scripts/run_coreutils_bench.py`：
     - CLI 参数：`--bench-root`（默认 `/sn640/NotDec-bin2llvm-Bench`）、`--compiler`（默认 `gcc13`）、`--opts`（逗号分隔，如 `O0,O2,O3,Os`）、`--subset-file` / `--cases` / `--all`、`--run-id`、`--jobs`（默认 8）、`--timeout`（单 case 秒数，默认 300）、`--snapshot-stages`（保存 `.gtirb` 与 `--dump-stages <snap>/stages --dump-stage-bitcode`）、`--start-stage`（支持从缓存快照增量起跑，如 `local-register-ssa` 自动匹配 `001-stack-frame-rewrite-after.bc`，`register-interface-rewrite` 自动匹配 `002-local-register-ssa-after.bc`）、`--config`、`--semantic-hints`、`--tool-bin`、`--update-latest`；
     - 单 case 执行链：
       a) 若未启用 `--start-stage` 且快照 `.gtirb` 不存在：先运行 `/usr/local/bin/ddisasm <bin> --ir <gtirb>` 缓存到 `snapshots/coreutils/<compiler>/<opt>/<name>/<name>.gtirb`；
       b) 运行 `notdec-native-llvm`（全量模式带 `--all-confirmed --gtirb <gtirb> --register-ssa-summary --metrics-json <metrics.json> -o <out.ll>`，若 `--snapshot-stages` 则同时加 `--dump-stages <snap>/stages --dump-stage-bitcode`）；记录 wall time、max RSS（通过 `/usr/bin/time -v` 或 `resource.getrusage` 子进程统计）、exit code、`lift.stderr`；
       c) 若 `out.ll` 生成成功：用 LLVM 22 `llvm-as <out.ll> -o <tmp.bc>` + `opt -passes=verify <tmp.bc> -disable-output` 验证并记录 `verify.log`（删临时 `.bc` 节省磁盘）；
       d) 若 `verify_ok`（或 `out.ll` 可解析）：运行 `notdec-native-llvm <out.ll> --register-read-audit > audit.txt 2>&1`；
       e) 写 `status.json`，包含：`case_id`, `compiler`, `opt`, `name`, `binary_size`, `exit_code`, `timed_out`, `wall_sec`, `max_rss_kb`, `verify_ok`, `audit_ok`, `error_class`（`ok` / `timeout` / `ddisasm_fail` / `lift_crash` / `lift_nonzero` / `verify_fail`）。
     - 写 `run_meta.json`（含 repo `git rev-parse HEAD`、tool sha256/mtime、命令行参数、启动与结束时间戳）。
     - 跑完后自动调用 `summarize_run.py` 生成汇总，若指定 `--update-latest` 则原子更新 `runs/latest` 软链。
  4. `scripts/summarize_run.py`：
     - 读取 `<run_dir>/cases/**/{status.json,metrics.json,audit.txt}`；
     - 解析 `metrics.json` 中的 `module.*`, `unknown.*`, `abi_undefined.calls`, `poison_operand_instructions`, `register_reads.*`, `verify.ok`；
     - 解析 `audit.txt` 中的 `reads`, `entry`, `range_entry`, `post_call`, `placeholders`, `unobserved`, `sinks`, `units`, `vararg consumers`, `unobserved <FN> [<reason>]`；
     - 输出：
       - `summary.tsv`：每 case 一行，涵盖状态、耗时、函数数、verify、`unknown_calls`、`abi_undefined_calls`、`poison`、`reads_total`（`local+boundary` 及 `audit_reads`）、`entry`、`range_entry`、`unobserved`、主要 `sinks`；
       - `summary.md`：总览表 + 按优化等级（`O0/O2/O3/Os`）分组统计表 + 异常/失败/verify 失败列表 + `unknown` Top reason/callee + 残留寄存器读 Top terminal sinks & units & vararg consumers + 残留读最多的 Top 15 case（附快速 `--register-read-trace` 调试命令提示）；
       - `triage.json`：结构化聚合结果，便于后续直接拆单修复。
  5. `README.md`：简明列出目录规范、常用命令（导入、跑子集、快照增量重跑、单 case `--register-read-trace` 调试）。
- **T1 验收**：
  - `python3 /sn640/NotDec-bin2llvm-Bench/scripts/ingest_coreutils_from_bench2.py` 退出 0，确认 `manifest.tsv` 共 535 行（每档 107 个），0 个含 debug/symtab；
  - 用 `O2/echo` 单测跑一次 `run_coreutils_bench.py --compiler gcc13 --opts O2 --cases echo --run-id smoke-check-echo --jobs 1 --snapshot-stages`，确认退出 0、`verify_ok=true`、`summary.md` / `summary.tsv` / `triage.json` 与 `snapshots/.../stages/001-stack-frame-rewrite-after.bc` 均生成；
  - 验证完成后清理掉临时 `runs/smoke-check-echo`（保留 `snapshots/` 中的 `O2/echo` 缓存无妨）。

### 3.2 工单 T2：执行 GCC 13 `smoke-14` 首轮基线（56 例）

- **目标**：在当前 `main`（`a80f8ee`）上对 `gcc13` × `O0/O2/O3/Os` × `coreutils-smoke-14`（56 个二进制）跑完首轮端到端基线，同时缓存 `.gtirb` 与 stage `.bc` 快照，输出 `summary.md`、`summary.tsv`、`triage.json`。
- **执行命令**：
  ```bash
  python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
    --compiler gcc13 \
    --opts O0,O2,O3,Os \
    --subset-file /sn640/NotDec-bin2llvm-Bench/configs/coreutils-smoke-14.txt \
    --run-id 20261209-baseline-gcc13-smoke14-a80f8ee \
    --jobs 8 \
    --timeout 300 \
    --snapshot-stages \
    --update-latest
  ```
- **T2 验收**：
  - 56 例全部执行完毕并落盘 `status.json`（不因单 case 崩溃/超时中断整批）；
  - `runs/20261209-baseline-gcc13-smoke14-a80f8ee/{summary.md,summary.tsv,triage.json,run_meta.json}` 完整生成，`runs/latest` 指向本次运行；
  - 汇报关键数字：通过/失败/超时/verify 失败数、`unknown` 总数与 Top reason、`poison` 总数、残留寄存器读总数与 Top terminal sinks / units / vararg consumers，以及按 `O0/O2/O3/Os` 分布对比。

---

## 4. 执行与实测记录

### 4.1 工单 T1 验收记录（目录搭建、GCC 13 导入与脚本验证）

- **执行方式**：独立 `dsh` 会话（`/tmp/dsh-20261209-01-t1.jsonl`，`exit=0`，`final.reason.kind=completed`，58 steps）。
- **交付清单**（全部位于 `/sn640/NotDec-bin2llvm-Bench/`，主仓库零改动）：
  - `README.md`、`configs/coreutils-smoke-14.txt`、`configs/default-pipeline.json`
  - `scripts/ingest_coreutils_from_bench2.py`、`scripts/run_coreutils_bench.py`、`scripts/summarize_run.py`（均具备可执行权限且 `--help` 退出 0）
  - `binaries/coreutils/manifest.tsv`（535 条数据行：`O0/O1/O2/O3/Os` 各 107 个 x86_64 ELF；跳过 5 个非 ELF 的 `README.md`；特殊文件名 `[` 正常入库）
  - `binaries/coreutils/gcc13/{O0,O1,O2,O3,Os}/` 与 `debug-info/coreutils/gcc13/{O0,O1,O2,O3,Os}/` 物理分离
- **编排者二次审计**：
  - `git status -s` 确认 `/sn640/NotDec/external/NotDec-bin2llvm` 源码零越界修改；
  - 随机抽检 `O0/ls`、`O2/[`、`O3/sort`、`Os/printf` 均为 `debug=0 symtab=0`；
  - 核查 `run_coreutils_bench.py` 严格绑定 LLVM 22 `/sn640/NotDec/llvm-22.1.0.obj/bin/{llvm-as,opt}`，`O2/echo` 全量（0.458 s）与 `--start-stage register-interface-rewrite` 增量（0.065 s）冒烟 `verify_ok=true` 且指标完全一致。

### 4.2 工单 T2 实测结果（GCC 13 `smoke-14` × `O0/O2/O3/Os` = 56 例首轮基线）

- **执行方式**：全新独立 `dsh` 会话（`/tmp/dsh-20261209-01-t2.jsonl`，`exit=0`，`final.reason.kind=completed`，46 steps）。
- **运行产物**：`/sn640/NotDec-bin2llvm-Bench/runs/20261209-baseline-gcc13-smoke14-a80f8ee/`（`runs/latest` 已指向此目录）；快照已完整缓存至 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/gcc13/{O0,O2,O3,Os}/`（56 个 `.gtirb` + 1,120 个 stage `.bc`，其中 56 个 `001-stack-frame-rewrite-after.bc` 均通过 `llvm-dis` 校验）。
- **总耗时**：整批并行（`--jobs 8`）**20.33 s**；单 case lift 中位 1.14 s、最大 4.89 s（`O3/ls`）、峰值 RSS 237 MB。

| Opt | Cases | OK / Verify | Unknown | ABI undef | Poison | Reads (local/boundary) | Entry / RangeEntry | Unobserved (dead) | Avg lift (s) |
|---|---:|---|---:|---:|---:|---|---:|---:|---:|
| O0 | 14 | 14 / 14 | 0 | 0 | 0 | **13** (5/8) | 6 / 7 | 0 | 1.72 |
| O2 | 14 | 14 / 14 | 0 | 0 | 0 | **109** (86/23) | 49 / 60 | 49 | 1.51 |
| O3 | 14 | 14 / 14 | 0 | 0 | 0 | **109** (77/32) | 49 / 60 | 48 | 1.71 |
| Os | 14 | 14 / 14 | 0 | 0 | 0 | **297** (260/37) | 68 / 229 | 45 | 1.10 |
| **合计** | **56** | **56 / 56** | **0** | **0** | **0** | **528** (428/100) | **172 / 356** | **142** | 1.51 |

- **Top terminal sinks**（单条读可命中多个 sink）：`store=289`（43 cases）、`intrinsic=73`（11 cases）、`address=72`（44 cases）、`control=40`（13 cases）、`external=21`（10 cases）、`abi_return=4`（1 case）。
- **Top units**：`RCX=125`、`R8=76`、`R11=61`（全来自 Os）、`RAX=53`、`RSP=49`（42 cases）、`R9=45`、`R10=44`、`RSI=15`、`ZMM0=12`、`RDX=11`、`RDI=9`、`ST1=8`、`FS_OFFSET=7`、`ST0=7`。
- **Top 残留读 case**：`Os/dd`（82）、`Os/ls`（63）、`Os/printf`（63）、`O2/sort`（56）、`O3/sort`（52）、`Os/sort`（52）、`O3/ls`（23）、`O2/ls`（16）、`Os/tail`（12）、`O2/md5sum`（10）。

### 4.3 编排者根因审计（实测 IR + `--register-read-trace` + `addr2line`/`objdump` 核实）

经编排者抽查真实 IR、`--register-read-trace` 与 debug-carrier 反汇编，首轮 56 例中暴露的问题已收敛为 **6 类清晰、正交的根因**：

1. **【P0 高影响，~150–250+ 条残留读】GCC `-Os` 变参调用前 `push <scratch>` 对齐垫片被 `stack-frame-rewrite` 跳过（`skipped_variadic`）**：
   - 实证：`Os/printf` `FUN_3ddf`（`vasnprintf`）与 `Os/dd` `FUN_6f88`（`vasnprintf`）各有 **60 条** `R8/R10/R11.clobber_read`（合计 120 条）；`Os/ls` 另有 55 条类似 `clobber_read`（`RCX/R11/RSI`）。
   - IR 定位：`Os/printf` `bb_5a52` 在调用变参 `__snprintf_chk(..., long double)` 前执行 `store i64 %R11, [RSP-8]`（即 GCC `-Os` 用 `push %r11` 替代 `sub $8, %rsp` 做栈对齐），因 `NativeStackPadSlotRewrite` 跳过变参调用（`Os/dd` 统计 `skipped_variadic=28`），未将其改写为纯栈偏移调整，导致死寄存器 `%r11/%r10/%r8` 向上穿透 `PHI` 链回溯到前序 `__snprintf_chk`/`realloc`/`__errno_location` 形成大量 `clobber_read`。
2. **【P0 语义缺陷】条件 `noreturn` 外部函数 `error(const_nonzero, ...)` 未截断，产生伪 fallthrough CFG 与虚假 `clobber_read`**：
   - 实证：`O2/md5sum` `main` 行 954 `call void (i64, i64, i64, ...) @error(i64 1, i64 0, ...)` 后继续落入 `%bb_2f80` 并生成 9 条 `RCX/RDX/R8/R9.clobber_read`；`Os/dd` `main`（9 条 `RDI/RCX/RSI`）与 `O3/ls` `main`（10 条 `RCX/RAX/ZMM1-4`）同根因。
   - 根因：glibc/gnulib `error(int status, ...)`（及 `error_at_line`）在 `status != 0` 时必然调用 `exit()` 永不返回；GCC 据此省略返回后路径的寄存器保持，不截断会导致错误的控制流合流。
3. **【P0 语义缺陷】外部函数返回值缺失导致返回寄存器退化为 `clobber_read`（如 `getpagesize()`）**：
   - 实证：`Os/dd` `main` 行 292-300 为 `call void @getpagesize()` 紧跟 `%RAX.clobber_read5572/5573` 拼成 `i32` 后 `sext` 存入全局变量。
   - 根因：`getpagesize` 既未列入内置 stdlib 外部原型表，也未在调用后 `partial_read(@RAX)` 场景下自动推断出 `RAX` 返回槽，属于真实的返回值语义缺失。
4. **【P1 高噪声，140/142 unobserved】`rpl_fcntl`（`O2/O3/Os sort`）变参序言未被 `NativeVarArgRecovery` 识别**：
   - 实证：`O2/sort` `FUN_a920`（`rpl_fcntl`，`./lib/fcntl.c:207`）显式写出 `gp_offset=16`、`overflow_arg_area=RSP+8`、`reg_save_area`，但未触发 `va_start` 识别，导致函数签名膨胀为 `{ i32, i64, i64, i64 } (i64 x6, i8)` 并在调用 `@fcntl` 后产生 38 条死 `clobber_read`（三档 `sort` 合计 140 条 `unobserved dead` 读）。
5. **【P1 广覆盖，49 条 `RSP.entry` / 42 cases】已识别 `va_start` 函数中内联 `va_arg` 仍残留 `%RSP.entry + 8`**：
   - 实证：`O2/echo` `FUN_4f80`（`version_etc`，`./lib/version-etc.c:230`）已识别并生成 `@llvm.va_start.p0`，但 GCC 内联展开的 `va_arg` 循环仍直接引用 `%unique_4700_871 = add i64 %RSP.entry, 8`（即 `overflow_arg_area` 初值）。
6. **【P2 前端/Lifter 杂项】**：
   - 56/56 二进制统一跳过 1 个函数：经 `addr2line`/`objdump` 核实全部为 CRT 入口 **`_start`**（`call *__libc_start_main` 后的 `hlt` 指令被 SLEIGH 建为自环直接跳转，GTIRB CFG 缺少自边导致 `missing successor` 跳过）；不涉及用户逻辑，修复优先级低于 P0/P1；
   - `x87` 未 lowering `FMUL/FSUBR`（5 cases 共 34 条：`ls`/`dd`）；
   - `wc` 中 `cpuid_brand_part1/2/3_info` Sleigh userop 未建模（4 档共 100 条占位）。

### 4.4 后续双 Worktree 并行修复拆单建议

下一步可按零交集文件边界，开启新的独立规划文件（`logs/20261209-02-...` 等）双 worktree 并行推进：

- **并行波次 1（P0 语义与 Os 最大头，文件集完全正交）**：
  - 主 worktree（`main`）：`NativeStackPadSlotRewrite` 支持安全改写变参调用前的 GCC `-Os` 对齐垫片 `push`（先读 `Arch2.md` 与 `NativeStackPadSlotRewrite.cpp` 确认安全判据，预计一次消掉 150–250+ 条 `Os` 残留读）；
  - 副 worktree（`/sn640/NotDec-bin2llvm2`）：① `truncateKnownNoReturnCalls` 支持 `error(const_nonzero, ...)` / `error_at_line(const_nonzero, ...)` 条件 noreturn 截断；② 补齐 `getpagesize` 等 POSIX/glibc 内置返回原型，并检查调用后 `partial_read(@RAX)` 为何未触发外部返回槽推断。
- **并行波次 2（P1 变参闭环 + Clang 22 语料扩展）**：
  - 主 worktree：`NativeVarArgRecovery` 支持 `rpl_fcntl` 类变参序言识别（消掉 `sort` 140 条 unobserved 读），并评估 `version_etc` 内联 `va_arg` 的 `%RSP.entry + 8` 表示；
  - 副 worktree / 独立任务（T3）：用 Clang 22 编译 coreutils（`O0/O2/O3/Os`）入库 `binaries/coreutils/clang22/` 并跑对比基线。

