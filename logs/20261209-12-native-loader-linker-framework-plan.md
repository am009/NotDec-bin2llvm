# Native 装载与链接框架（Loader / Linker Layer）架构规划

## 原始 prompt

```text
阅读logs/20261209-11-code-address-constant-symbolization-plan.md，当前需要梳理一下现有的各种地址的来源吧，为什么不统一？考虑怎么加入一个链接的框架，处理类似链接器的步骤。讨论怎么对应上glibc linux处理二进制运行的准备阶段。梳理看看能不能梳理出在哪个阶段怎么加这个链接框架合适，是不是要处理重定位项的问题？

思考一下，链接这个步骤处于运行二进制的哪一个地位？目前看的话，应该是在非常早的一个位置。然后进一步思考，链接器到底提供了哪些信息以及做了什么，对应映射到我们当前的binary lifting任务上，需要提供哪些接口和现有的获取地址的逻辑进行交互？

先规划，先不开始做。
```

```text
建立一份新的文档吧，把规划写进去。另外，看看docs/reference/tinylinker.h有没有帮助。
```

关联问题单：`logs/20261209-11-code-address-constant-symbolization-plan.md`（代码地址常量误符号化：`ptrtoint (ptr @FUN_2000 to i64)` 被当常数 `8192 / BUFSIZ` 使用）。

---

## 计划总览

1. **建立纯 ELF 装载与链接层（Phase 0：`NativeLinkedImage` + `NativeLoaderLinker`）**：置于 ELF 解析之后、Discovery 与 Lifting 之前，模拟 Linux 内核 `execve` 装载 + `ld.so` 动态重定位 + `PT_GNU_RELRO` 冻结，成为内存映像、符号空间、重定位绑定、PLT/GOT 跳板与运行时胶水边界的唯一权威来源。
2. **引入统一地址解析视图（`NativeAddressResolver`）**：合流 `NativeLinkedImage` 与 `NativeDiscovery` 发现的内部函数/PC thunk，一次性完成唯一 LLVM 符号名分配，取代 `PcodeLoweringConfig` 的 5 张分散地址表及 `tools/notdec-native-llvm.cpp` 的 3 次重复拼表。
3. **带地址出处（`ConstantAddressOrigin`）的符号化机制**：在 `PcodeLowerer` 中区分 `PcRelativeLea` / `DirectMemoryAddr` / `PicBaseOffset` / `RawImmediate`，结合 `ET_DYN`（PIE）vs `ET_EXEC` 链接模型，从根源解决 `20261209-11` 的标量立即数误符号化问题。
4. **快照自包含的链接元数据导出**：把下游 IR pass 所需的链接事实（含 `PT_GNU_RELRO` 只读证明）统一导出为结构化模块元数据，保证 `--dump-stage-bitcode` / `--start-stage` 快照重跑与全量运行严格等价。
5. **分两期演进**：Phase 1 完成框架就位、重定位收口、RELRO 接入与 `0x2000` 误符号化根治；Phase 2 深化外部数据对象（`COPY` / `GLOB_DAT`）、RELRO 虚表/回调表 LLVM 全局物化、i386 PIC 地址符号化、`IRELATIVE`（IFUNC）与 TLS 语义。

---

## 一、现状盘点：现有的各种地址来源，以及为什么不统一

当前仓库里，“虚拟地址 → 语义实体”的解析分散在 **4 个层级、9 套局部数据结构** 中，各自只处理自己眼前的局部场景。

### 1.1 现有地址与重定位来源清单

| 类别 | 当前实现位置 | 数据载体 | 现状局限与断层 |
|---|---|---|---|
| **虚拟内存映像（3 套）** | `lib/elf/LiefElfLoadImage.cpp:12-59`<br>`lib/discovery/NativeAnalysis.cpp:127-162`<br>`tools/notdec-native-llvm.cpp:938-961` | `LiefElfLoadImage`（仅 `PT_LOAD && X`）<br>`NativeProgramState::MemoryRanges/Sections`<br>`!notdec.memory_map` metadata | 同一份 ELF 字节被拷贝两份；`!notdec.memory_map` 只写不读；未解析 `PT_GNU_RELRO` 与 `PT_TLS`；数据段无 LLVM 全局表示，统一落成裸 `inttoptr i64 VA` |
| **重定位项（4 处重复消费）** | `lib/discovery/NativeElfFacts.cpp:23-245`<br>`lib/discovery/NativeX86Patterns.cpp:860-877`<br>`tools/notdec-native-llvm.cpp:911-922, 1879-1905` | `Relocations`、`RelocatedPointers(slotVA -> targetVA)`、`!notdec.relocation.function_pointer`、`!notdec.preserved.functions` | `RelocatedPointers` 只保留数值映射，丢失符号名、外部对象和类型；未处理 `COPY`（`stdout`/`stderr`/`optarg` 等）、TLS 重定位、本地 `ABS64/32`；`IRELATIVE` 标为 `resolver` 但无后续消费；重定位仅作用于 discovery 的 `readPointer()`，未反映到 IR 内存视图 |
| **代码/调用目标（5 张独立 map）** | `include/notdec-bin2llvm/core/PcodeToLLVM.h:41-67`<br>`tools/notdec-native-llvm.cpp:868-925, 1005-1023` | `DirectCallTargets`<br>`ExternalCallTargets`<br>`IndirectExternalCallTargets`<br>`ThunkCallTargets`<br>`CodeAddressTargets` | 由 CLI 胶水层 `planNativeCallTargets()` 现拼（在 `main()` 中被重复调了 3 次）；单函数模式漏填 `CodeAddressTargets` 与 `ThunkCallTargets`；`CodeAddressTargets` 漏了 `isNativeRuntimeFunction` 过滤 |
| **指令内常量地址** | `lib/core/PcodeLowererOps.cpp:70-80`<br>`lib/core/PcodeLowererCore.cpp:731-800` | `PcodeLowerer::read()` 纯按数值查 `CodeAddressTargets`；i386 PC thunk 折成 `ConstantInt` | SLEIGH 把 RIP-relative `lea` 和标量 `movl $0x2000` 都输出成 `(const, 8)`，`read()` 不知出处导致 `BUFSIZ=0x2000` 撞上 `.init` 的 `FUN_2000`；i386 PIC 基址加偏移在 `InstCombine` 才折叠，根本进不到 `CodeAddressTargets` |
| **间接槽 / 跳转表** | `lib/discovery/NativeX86Patterns.cpp:5-26, 900-1078`<br>`lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp:180-390` | 汇编文本正则反推 `LEA reg,[0x...]`；IR 末尾按 `!notdec.relocation.function_pointer` 扫 `load(inttoptr(slot))` | 不知道 `PT_GNU_RELRO` 只读保证，只能对每个槽全模块保守扫描逃逸；`PcodeLowerer` 的 `SourceRamByVarnode` 只跟单步 `COPY`，跨指令即失效 |

### 1.2 不统一的 4 个结构性根因

1. **缺少“装载与链接后的程序映像”这一 Phase 0 核心模型**：ELF 布局、重定位、符号表、GOT/PLT、运行时入口都是静态/动态链接阶段就已经确定的程序映像事实，当前却散落在 discovery、CLI 胶水层、`PcodeLowerer` 和后置 pass 里各自重写一遍半截子链接器。
2. **把“依赖加载基址的可重定位地址”和“与基址无关的标量立即数”混为一谈**：
   - 这是 `20261209-11` 的深层根因。在 PIE（`ET_DYN`）下，真实代码/数据地址的运行时值是 `LoadBase + LinkVA`（基址相关），而 `BUFSIZ = 0x2000` 是恒定标量 `0x2000`（基址无关）。
   - 当前 lifter 隐含设 `LoadBase = 0`，且在 `PcodeLowerer::read()` 处丢失了该常量究竟来自 PC-relative 寻址（`LEA`）还是普通立即数（`MOV $imm`）的出处信息，因此任何数值恰好等于某函数入口 VA 的整数都会被误符号化（即使只过滤 `.init`，将来普通用户函数落在 `0x4000`/`0x10000` 仍会碰撞）。
3. **只有“函数”是一等符号，数据段 / 外部数据对象 / 不可变重定位槽没有统一身份**：每遇到新场景就外挂一张旁路表或临时 metadata。
4. **运行时胶水 / 跳板分类散落且口径漂移**：`isNativeRuntimeFunction` / `isPltStubAddress` / `IsPcThunk` 在 7 处分别实现，极易遗漏。

---

## 二、链接在运行二进制中的地位：对应 Linux + glibc 运行准备阶段

在真实 Linux 上，CPU **从未执行过磁盘上未重定位的 ELF 字节**；在 `main()` 第一条指令执行之前，内核与动态链接器 `ld.so` 已经完成了完整的装载、符号绑定、重定位与保护冻结。因此，在 binary lifting 中，链接框架必然处于**最前端（紧接 ELF 解析之后、反汇编与 lifting 之前）**。

### 2.1 Linux + glibc 运行准备阶段 → Binary Lifting 映射

| 运行准备阶段 | 真实执行主体与动作 | 映射到 Binary Lifting（符号化模拟装载/链接） |
|---|---|---|
| **Stage 0: 静态链接（构建期）** | `ld`/`lld` 合并节、分配 link-time VA、解析模块内静态重定位、把未决外部引用与 PIE 指针写入 `.dynsym`/`.rela.*`/`.got`/`.plt`/`.dynamic` | 输入 ELF 文件本身；识别文件形态（`ET_EXEC` / `ET_DYN` PIE / `ET_DYN` DSO / `ET_REL`）及是否存在 `DT_TEXTREL` |
| **Stage 1: 内核装载（`execve` → `load_elf_binary`）** | 决定加载基址 `l_addr`（`ET_EXEC` 为 `0`，`ET_DYN` 为非零 ASLR 基址）；映射全部 `PT_LOAD`（R/W/X 权限，`p_memsz > p_filesz` 末尾补零形成 `.bss`）；设置初始栈/auxv 并交权给 `PT_INTERP` (`ld.so`) | 构建**唯一内存映像视图**：统一整合全部 `PT_LOAD` + `.bss` 补零 + 节归属与权限；明确区分“基于 `LoadBase` 的可重定位地址”与“基址无关标量” |
| **Stage 2: 动态依赖与符号作用域（`ld.so` `dl_main`）** | 递归加载 `DT_NEEDED`，构造 `link_map` 与全局符号查找作用域（含符号版本 `DT_VERSYM`/`VERNEED`、弱符号 `STB_WEAK`、符号抢占规则） | 构建**统一符号实体空间**：合并 `.symtab`/`.dynsym`/版本信息，把内部函数、内部数据、外部导入函数、外部导入数据、弱未定义符号、IFUNC 全部统一建模为带角色标签的实体（可挂载 `--external-prototypes` / `--semantic-hints`） |
| **Stage 3: 动态重定位（`ld.so` `_dl_relocate_object`）** | 按 `.rela.dyn`/`.rela.plt`/`.relr.dyn` 将内存槽位填为最终地址：`RELATIVE`、`GLOB_DAT`、`JUMP_SLOT`、`ABS64/32`、`COPY`、`IRELATIVE`、TLS 重定位 | **系统处理重定位项**：不写成随机数值，而是求值为结构化符号绑定 `SlotVA -> { Kind, TargetEntity, Addend, Width, IsRelroImmutable }`；同时基于 `JUMP_SLOT`/`GLOB_DAT` 统一解析 PLT/GOT 跳板 |
| **Stage 4: RELRO 冻结与 TLS 初始化（`_dl_protect_relro`）** | 将 `PT_GNU_RELRO` 覆盖区间（`.data.rel.ro`、`.got`、`BIND_NOW` 下的 `.got.plt`、`.init_array`）置为 `PROT_READ`；按 `PT_TLS` 建立主线程 TLS 与 `%fs:0x28` canary | **获得严格的“重定位后只读”证明**：RELRO 区间内的重定位槽（虚表、只读回调表、`BIND_NOW` GOT）在用户代码运行期不可写，强于全模块逃逸扫描；记录 `PT_TLS` 模板供后续 TLS/FS 解析 |
| **Stage 5: CRT 初始化与入口交接** | 执行 `PREINIT_ARRAY`/`INIT`/`INIT_ARRAY`（`frame_dummy`、C++ 全局构造），进入 `_start` → `__libc_start_main` → `main` | 准确标定**应用代码 vs 运行时胶水（`RuntimeGlue`）**边界：`_start`、`DT_INIT`/`FINI`、`INIT_ARRAY`、`frame_dummy`、`*_tm_clones`、`__do_global_dtors_aux`、PLT 桩由链接层统一打标 |

### 2.2 为什么必须系统处理重定位项

1. **现代 Linux 二进制默认 PIE + Full RELRO**：数据段里的函数指针、虚表项、全局指针初始化值、外部库引用在磁盘字节里都是 `0` 或 link-time addend，**重定位表是还原其真实目标的唯一权威来源**。
2. **重定位类型决定目标语义**：
   - `RELATIVE`：模块内函数/数据指针（+ addend，如虚表地址点 `vtable + 16`、字符串指针）；
   - `JUMP_SLOT`：外部（或可抢占）函数调用槽，与 PLT 桩配对；
   - `GLOB_DAT`：需结合符号类型（`STT_FUNC` vs `STT_OBJECT`）区分外部函数指针与外部数据对象（如 `__stack_chk_guard`、外部全局变量）；
   - `ABS64`/`ABS32`（`X86_64_64`/`X86_32`）：数据段中的外部或内部绝对指针（可带 addend）；
   - `COPY`：主程序 `.bss` 槽位承接共享库导出的全局数据（`stdout`/`stdin`/`stderr`/`optarg`/`optind`）；
   - `IRELATIVE`：IFUNC 解析器槽位，保留 resolver 身份而非误当普通目标函数；
   - `TPOFF`/`DTPMOD`/`DTPOFF`：TLS 偏移与模块 ID 绑定。
3. **重定位 + `PT_GNU_RELRO` 共同决定槽位可变性**：区分“链接后冻结的只读槽”与“运行期可变槽”，直接赋能函数指针提升与后续虚表/常量传播。

---

## 三、`docs/reference/tinylinker.h` 参考价值评估

`docs/reference/tinylinker.h`（MIT, v0.1.0, ~27k 行单头文件 C 实现，涵盖 ELF/PE/Mach-O 与 x86_64/i386/arm64/arm/riscv64）已完整阅读评估，结论明确：**不应作为第三方依赖直接集成，但极具架构与规范参考价值。**

### 3.1 为什么不直接集成

1. **方向相反（静态链接生成端 vs 动态装载消费端）**：`tinylinker` 的角色对应 `ld`（输入 `.o`/`.a`/`.so` 符号表，patch 编译期重定位，**生成** `.plt`/`.got`/`PT_GNU_RELRO` 和可执行文件/进程内 JIT 镜像）；而我们需要的是对应 `execve + ld.so` 的**符号化逆向装载/链接器**（读取已链接好的 `ET_EXEC`/`ET_DYN`，反向求值动态重定位并向上游/下游提供只读符号查询接口）。
2. **缺少现代动态链接器的关键运行期特性**：`tinylinker` 未覆盖 `.plt.sec`（CET/IBT）、`.plt.got`、`R_*_IRELATIVE`（IFUNC）、`.relr.dyn` 等现代 Linux 发行版常见动态链接结构。
3. **工程成本不匹配**：本仓库已集成 `LIEF` 负责 ELF 解析，引入 27k 行且 32/64 位需分双编译单元（`TINYLINKER_CORE32`）的 C 静态链接器会带来不必要的构建与维护负担。

### 3.2 值得直接借鉴的 5 项设计经验

| 借鉴点 | `tinylinker.h` 对应位置 | 如何融入我们的框架 |
|---|---|---|
| **1. 声明式架构描述符表 `tli_Arch`** | `docs/reference/tinylinker.h:2625-2668`<br>`x86_64`: `L12031-12073`<br>`i386`: `L13803-13838` | 定义 `NativeLinkArchTraits` 表驱动（记录各架构的 `r_data_ptr`/`r_jmp_slot`/`r_glob_dat`/`r_copy`/`r_relative`/`r_irelative`/默认装载基址/PLT 特征），彻底替代当前散落在多处的 `if (arch == ...)` 与字符串比较 `"X86_64_GLOB_DAT"` |
| **2. 表驱动重定位属性分类** | `L11565-11611` (`x86_64_reloc_class`)<br>`L13476-13507` (`i386_reloc_class`)<br>`L14458-14530` (`tl_reloc_class.c`) | 将每个架构的重定位号查表映射到规范化语义属性（代码 vs 数据、是否绑定符号/隐式 addend、TLS 槽宽 1 word vs 2 words），新增 `arm64`/`riscv64` 时只需添一张表 |
| **3. 格式无关的规范化重定位语义枚举** | `L628-673` (`tl_RelocKind`) | `NativeLinkedImage` 对外只暴露架构无关的 `RelocationKind`，下游 discovery/lifting/IR pass 完全隔离底层 ELF 重定位号 |
| **4. x86-64 / i386 PLT、REL 隐式 addend 与 Variant II TLS 精确规范** | `L11614-11735`、`L13510-13632`<br>`L11920-12018`、`L13726-13791` | 作为解析与单测的精确对照：PLT0 结构（x86-64 `GOT+8/+16` vs i386 `GOT+4/+8`）、i386 绝对 vs `%ebx`-relative PLT、i386 `Elf32_Rel` 隐式 addend 读法、Variant II TLS 负偏移（`value - tls_end`）及 GD/LD/IE/LE 序列形态 |
| **5. `PT_GNU_RELRO` 分组语义与未来扩展边界** | `L7589-7810` (RELRO 段分组)<br>`L14535+` (PE), `L18688+` (Mach-O) | 明确 RELRO 页边界只读语义；若未来需要支持直接 lift 未链接的 `.o`（`ET_REL`）或扩展到 PE（RVA/IAT/.reloc）与 Mach-O（chained fixups），可直接参考其静态重定位公式与格式抽象 |

---

## 四、框架架构、管线位置与接口设计

### 4.1 管线位置与边界

```text
ELF 文件 (LIEF::ELF::Binary)
   │
   ▼
[新增] Stage 0: NativeLoaderLinker  ──→  产出不可变模型 NativeLinkedImage
   │  • 内存映像与权限布局 (PT_LOAD + .bss + PT_GNU_RELRO + PT_TLS)
   │  • 文件形态 (ET_EXEC / ET_DYN / ET_REL / DT_TEXTREL)
   │  • 统一符号实体空间 (Internal/External × Func/Data/Ifunc/Tls + RuntimeGlue 标签)
   │  • 重定位求值引擎 (RelocatedSlots: RELATIVE / JUMP_SLOT / GLOB_DAT / ABS / COPY / IRELATIVE / TLS)
   │  • 跳板与启动钩子表 (PLT/.plt.sec/.plt.got + DT_INIT/INIT_ARRAY/e_entry)
   │  (纯 ELF/Link 层：不依赖 SLEIGH、GTIRB、LLVM，独立秒级单测)
   │
   ▼
Stage 1: NativeDiscovery (GTIRB / SLEIGH / JumpTable / PcThunk)
   │  • 复用 NativeLinkedImage（移除重复的段解析、重定位解析、PLT 推断、runtime 过滤）
   │  • 补充纯二进制分析事实：无符号内部函数与 CFG、i386 get_pc_thunk、跳转表
   │
   ▼
[新增] 合流层: NativeAddressResolver(NativeLinkedImage, NativeProgramState)
   │  • 一次性分配唯一 LLVM 符号名（消除 main() 3 次重复 planNativeCallTargets）
   │  • 统一 --all-confirmed 与单函数模式
   │  • 作为 PcodeLowerer 获取地址/符号语义的唯一查询接口
   │
   ▼
Stage 2: PcodeToLLVM (SLEIGH -> LLVM IR)
   │  • LiefElfLoadImage 退化为 NativeLinkedImage 的薄适配器
   │  • PcodeLowerer 携带 ConstantAddressOrigin 查询 NativeAddressResolver
   │  • 向 llvm::Module 导出统一结构化链接元数据（保证快照重跑自包含）
   │
   ▼
Stage 3: LLVM IR Pipeline
   │  (instcombine -> stack-frame-rewrite -> local-register-ssa -> register-interface-rewrite
   │   -> function-pointer-promotion -> post-rewrite-peephole -> final-cleanup)
   │  • 仅消费标准 IR 与模块内链接元数据，不回查 ELF（兼容 --dump-stage-bitcode / --start-stage）
```

### 4.2 核心数据模型与接口定义

#### （1）`NativeLinkedImage`（建议位置：`include/notdec-bin2llvm/link/`、`lib/link/`）

零 LLVM/SLEIGH 依赖，只由 `NativeLoaderLinker::build(const LIEF::ELF::Binary &)` 构造，对外只读：

- **映像与权限视图（Loader）**
  - `binaryKind() -> NativeBinaryKind`（`Executable` / `PieOrShared` / `Relocatable`）
  - `hasTextRelocations() -> bool`（检查 `DF_TEXTREL` / `DT_TEXTREL`）
  - `pointerSize()`、`isBigEndian()`、`arch()`
  - `readBytes(uint64_t va, uint64_t size, std::vector<uint8_t> &out) -> bool`
  - `readRawPointer(uint64_t va) -> std::optional<uint64_t>`
  - `readRelocatedPointer(uint64_t va) -> std::optional<uint64_t>`
  - `isMapped(uint64_t va)`、`isExecutable(uint64_t va)`、`isWritableAtRuntime(uint64_t va)`（自动扣除 `PT_GNU_RELRO` 区间）
  - `sectionAt(uint64_t va)`、`relroRanges()`、`tlsTemplate()`

- **符号与实体视图（SymbolSpace）**
  - `NativeLinkedEntity`：`Id`、`Kind`（`InternalFunc`/`InternalData`/`ExternalFunc`/`ExternalData`/`Ifunc`/`Tls`/`PltStub`）、`Role`（`Application`/`RuntimeGlue`/`LinkTrampoline`）、`Address`（外部符号为空）、`Size`、`Name`、`Aliases`、`Version`、`Binding`、`IsExported`
  - `entityById(id)`、`entityAt(va)`、`entitiesByName(name)`
  - `isRuntimeGlueAddress(va)`、`isRuntimeGlueName(name)`（全局唯一判定点）

- **重定位与跳板视图（RelocationEngine & Trampolines）**
  - `NativeRelocationKind`（架构无关）：`Relative`、`JumpSlot`、`GlobDat`、`Absolute`、`Copy`、`IRelative`、`TlsTpOff`、`TlsDtpMod`、`TlsDtpOff`、`Unsupported`
  - `NativeRelocatedSlot`：`SlotAddress`、`Width`、`Kind`、`TargetEntityId`、`TargetAddress`、`Addend`、`IsRelroImmutable`、`IsLazyPlt`、`RawTypeName`
  - `relocationAt(uint64_t slotVA) -> const NativeRelocatedSlot *`
  - `relocations()`、`relocationsTargeting(uint64_t targetVA)`
  - `pltEntryAtStub(uint64_t stubVA)`、`pltEntryAtGot(uint64_t gotVA)`
  - `startupHooks()`（`EntryPoint`、`DtInit`、`DtFini`、`PreInitArray`、`InitArray`、`FiniArray`）

#### （2）`NativeAddressResolver`（合流 `NativeLinkedImage` + `NativeProgramState`）

取代 `PcodeLoweringConfig` 的 5 张地址表，提供 4 类语义查询接口：

1. **直接调用与跨函数尾跳**
   ```cpp
   ResolvedCallTarget resolveDirectCall(uint64_t targetVA) const;
   // Kind: InternalFunction(llvmName) | ExternalFunction(llvmName)
   //     | PcThunk(regName) | Unresolved(targetVA)
   ```
   统一服务 `lowerCall`、`lowerTerminator(Branch/CBranch)`、`prepareX86PcThunkSuppression`。

2. **已知内存槽间接调用/尾跳**
   ```cpp
   ResolvedIndirectSlot resolveIndirectSlot(uint64_t slotVA) const;
   // Kind: ExternalFunction(llvmName)      // JUMP_SLOT / external GLOB_DAT / ABS / plt0
   //     | RelroInternalFunction(llvmName) // RELRO 冻结的 RELATIVE 函数指针槽
   //     | MutableRelocatedSlot(initName)  // 可写槽，保留内存 load 交下游提升
   //     | NormalMemory
   ```
   统一服务 `lowerCallInd`、`lowerTerminator(BranchInd)` 及 `NativeX86Patterns`。

3. **带出处的常量地址符号化（直接根治 `20261209-11`）**
   ```cpp
   enum class ConstantAddressOrigin {
     PcRelativeLea,      // x86-64: LEA reg, [rip + disp]（SLEIGH Body 含 [0x...]）
     DirectMemoryAddr,   // ram 空间直接访问地址
     PicBaseOffset,      // i386: get_pc_thunk + disp
     RawImmediate,       // MOV / CMP / ADD / PUSH 等纯立即数
   };

   ResolvedConstant resolveConstant(uint64_t value, uint32_t byteSize,
                                    ConstantAddressOrigin origin) const;
   // Kind: ScalarInteger | FunctionRef(llvmName) | GlobalDataRef(llvmName, offset)
   ```
   **三重防线规则**：
   - **防线 1（链接模型约束）**：当 `BinaryKind == PieOrShared (ET_DYN)` 且 `!hasTextRelocations()` 时，`RawImmediate` **直接返回 `ScalarInteger`**，绝不符号化。PIE 下 `movl $0x2000, %edx`（`BUFSIZ`）在此彻底短路，即使将来普通用户函数落到任何低地址也不会再撞车。
   - **防线 2（寻址出处判定）**：在 `PcodeLowerer` 利用 `PcodeOpView` 已有的 `Mnemonic`/`Body`（`include/notdec-bin2llvm/core/Pcode.h:112-118`）准确区分 `LEA reg,[0x...]`（`PcRelativeLea`）与 `MOV`/`ADD`/`CMP` 的纯立即数（`RawImmediate`）。
   - **防线 3（实体角色过滤）**：即使进入合法地址出处（`PcRelativeLea` / `PicBaseOffset` 或 `ET_EXEC` 下的 `RawImmediate`），由 `NativeAddressResolver` 统一排除 `RuntimeGlue`（`_start`/`_init`/`_fini`/`frame_dummy`/`.init`/`.fini`）与 `PcThunk`，消除遗漏。

4. **静态内存槽查询与模块元数据导出**
   - `resolveStaticMemory(uint64_t va, uint32_t size, bool isWrite) -> ResolvedMemorySlot`：第一期支持 GOT 外部函数槽识别，第二期无缝承接 `COPY` / `GLOB_DAT` 外部数据与 RELRO 常量表物化。
   - `exportToModuleMetadata(llvm::Module &module)`：统一导出 RELRO 区间、重定位函数指针槽（含 `relro=true/false`）、`preserved.functions`、映像模式，保证快照重跑 100% 一致。

### 4.3 与现有模块的交互替换清单

| 现有模块 | 接入后的改动 |
|---|---|
| `lib/elf/LiefElfLoadImage.cpp` | 改为包装 `const NativeLinkedImage &`，移除独立的 `PT_LOAD` 遍历与字节拷贝 |
| `lib/discovery/NativeAnalysis.cpp`、`NativeElfFacts.cpp` | `NativeProgramState` 持有 `const NativeLinkedImage &`；`ElfLoadAnalyzer`/`RelocationPltAnalyzer` 迁移至 `NativeLoaderLinker`；`ElfEntryAnalyzer`/`ElfSymbolAnalyzer` 直接消费 `NativeLinkedImage` 并复用其 `RuntimeGlue` 标签 |
| `lib/discovery/NativeX86Patterns.cpp` | `isExternalFunctionPointerRelocationAt()` 直接查询 `image.relocationAt(va)` |
| `tools/notdec-native-llvm.cpp` | 删除 3 次重复 `planNativeCallTargets()`、手工构造 `codeAddressTargets`/`functionPointerSlots`/`preservedFunctions`；全量与单函数路径统一构造 `NativeLinkedImage` → `Discovery` → `NativeAddressResolver` |
| `include/notdec-bin2llvm/core/PcodeToLLVM.h`、`lib/core/PcodeLowerer*.cpp` | 用 `const NativeAddressResolver *` 替代 5 张地址 map（合成测试保留轻量 builder）；`read()` 接收 `ConstantAddressOrigin` |
| `lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp` | 读取统一导出的重定位槽元数据；对 `relro=true` 槽直接利用只读证明安全提升，可写槽保留现有写/逃逸分析 |

---

## 五、分阶段实施计划与验收标准

### Phase 1：链接框架就位 + 重定位收口 + 根治 `0x2000` 误符号化

1. **建立 `NativeLinkedImage` 与 `NativeLoaderLinker`**（`include/notdec-bin2llvm/link/`、`lib/link/`）
   - 借鉴 `tinylinker.h` 的表驱动思路实现 `NativeLinkArchTraits`（先覆盖 x86-64 与 i386）。
   - 解析 `PT_LOAD`（含 `.bss`）、`PT_GNU_RELRO`、`PT_TLS`、`DT_TEXTREL`/`DT_BIND_NOW`/`DT_INIT*`/`DT_FINI*`、完整动态/静态符号表与重定位表（`RELATIVE`/`JUMP_SLOT`/`GLOB_DAT`/`ABS64/32`/`COPY`/`IRELATIVE`/TLS）、PLT（`.plt`/`.plt.sec`/`.plt.got`/legacy `.plt`）。
   - 编写独立轻量单测（覆盖 `ET_DYN` PIE、`ET_EXEC`、RELRO 只读判定、`COPY`/`GLOB_DAT`/`JUMP_SLOT`/`RELATIVE`/`IRELATIVE` 分类、运行时胶水判定）。
2. **Discovery 与 `LiefElfLoadImage` 切换到 `NativeLinkedImage`**
   - 保持 `notdec-native-discover` 输出与既有单测等价，删除重复解析代码。
3. **引入 `NativeAddressResolver` 并改造 `PcodeLowerer`**
   - 收口 `PcodeLoweringConfig` 与 `tools/notdec-native-llvm.cpp`。
   - `PcodeLowerer::read()` 接入 `ConstantAddressOrigin` 三重防线。
   - 补充 `pcode_to_llvm_test` 回归用例：PIE 下 `movl $0x2000, %edx` 保持 `i64 8192`；PIE 下 `lea func(%rip), %rdi` 保持 `ptrtoint @func`；`ET_EXEC` 下 `mov $func, %edi` 保持 `ptrtoint @func` 但运行时胶水不符号化。
4. **导出统一链接元数据并升级 `NativeFunctionPointerPromotion`**
   - 接入 `IsRelroImmutable` 字段，保证快照重跑一致性。
5. **实测验收**
   - `fortune` x86_64：4 处 `0x2000`（`fgets` 缓冲区大小、`__sprintf_chk` 对象大小）全部恢复为 `8192`，零 `ptrtoint @FUN_2000`，`reads=0`/`unknowns=0` 基线不退化；
   - `fortune` i386、`wrk`、coreutils smoke（`echo`/`ls`/`tail`）：合法回调（如 `atexit(close_stdout)`、`pthread_create(..., thread_main)`）完整保留，全量单测与 `llvm-as` + `opt -passes=verify` 通过。

### Phase 2：数据段与动态链接对象深化（按需逐项推进）

1. **外部数据对象符号化**：将 `R_*_COPY`（`stdout`/`stdin`/`stderr`/`optarg`/`optind`）与 `GLOB_DAT` 外部数据对象符号化为 LLVM `external global`。
2. **RELRO 常量数据/虚表/回调表物化**：将 `.data.rel.ro` 中的重定位指针表物化为带 `ptr @FUN` 初始值的 `constant` LLVM `GlobalVariable`，逐步淘汰 `@llvm.used` 兜底（衔接 `logs/20261203-09-native-cxx-vtable-eh-plan.md`）。
3. **i386 PIC 地址符号化**：打通 `get_pc_thunk + disp`（`PicBaseOffset`）到函数与数据符号的解析。
4. **`IRELATIVE`（IFUNC）与 `PT_TLS` 语义接入**：支持静态 PIE/多版本函数解析器及 TLS 偏移符号化。
5. **未来扩展**：多模块协同链接（`NativeLinkSession` 对齐 `ld.so` 多 `link_map` 作用域）、`ET_REL`（`.o`）静态重定位支持与新架构（`arm64`/`riscv64`）表项扩展。

---

## 六、进入实现前待确认的设计点

1. **架构边界与 `Arch2.md` 同步**：确认在 `ELF -> Discovery -> PcodeToLLVM` 之间新增 `NativeLoaderLinker` / `NativeLinkedImage` 前端阶段，并在落地时同步更新 `Arch2.md`。
2. **PIE vs 非 PIE 立即数符号化规则**：
   - `ET_DYN` 且无 `DT_TEXTREL`：彻底禁止 `RawImmediate` 符号化；
   - `ET_EXEC`：允许 `RawImmediate` 命中合法的非运行时内部函数（排除 `RuntimeGlue` 与非代码段地址）。
3. **PLT 桩取址策略**：当代码通过 `lea foo@PLT(%rip)` 取外部函数地址作为回调（如 `qsort(..., strcmp)`）时，Phase 1 先保持现状（仅符号化内部函数）还是直接解析为 `ptrtoint (ptr @strcmp to i64)`？
