# C++ 虚函数表与异常解析：clang IR 表示、hexx64 实测与落地规划（2026-12-03）

## 0. 用户原始 prompt

> - 当前IR中还存在一些问题，阅读logs/20261203-08-hexx64-missing-call-arguments.md，如果想要支持对虚函数表，和C++异常的解析，从而提升IR质量，该怎么做合适？毕竟clang也是支持C++的，clang它自己在表示异常的时候会在IR中怎么表示呢？虚函数这种也同理。
>
> paper/文件夹里面看看有没有和C++分析有关的论文，介绍一下思路，以及对应的开源项目是否值得使用？

## 1. 结论摘要

1. **clang 的 C++ IR 表示是"目标形态"，不是能直接喂给二进制的工具**：clang 从源码生成
   `invoke`/`landingpad`/`personality`/`resume` 与 `@_ZTV*`/`@_ZTI*`/`@_ZTS*` 全局；二进制里对应的事实
   在 `.eh_frame`（FDE + CIE 的 `P`/`L` 增强）和 `.gcc_except_table`（LSDA）以及 `.data.rel.ro`（虚表）里，
   需要我们自己反向解析。LLVM 没有现成的"C++ EH/虚表恢复"工具，`llvm-dwarfdump --eh-frame`
   只解 CFI 不解读 LSDA。
2. **两个日志问题的主因都不是"没有 C++ 支持"**：
   - 412 个 `FUN_29a660` 跳板调用缺参：根因是外部 `qalloc_or_throw` 没有原型（被推成
     `i64 (...)` 且 0 固定参），跳板本身既不读也不写 `RDI`，`localDefinitionPrefix` 因此返回 0。
     虚表/异常解析都救不了；正解是 `--semantic-hints` 外部原型或"跳板形状从调用者反向传播"。
   - 6 个虚调用缺 `this`：它们是**间接尾调用**（`jmpq *off(%rax)`），`this` 在 `RDI` 里，而 IR 的
     `tail call void %fn()` 把"调用者当前寄存器状态"整个丢掉了。虚表识别能补出 `this` 和槽号，但
     通用修复是"间接尾调用继承调用者的 ABI 输入前缀"（与已有的返回槽继承对称）。
3. **C++ 事实解析的收益要分层看**：
   - **事实层（LSDA/虚表扫描 + 元数据标注 + 调用形状修正）**：低成本、零 IR 结构风险，直接改善
     1,326 条两级查表型间接调用（hexx64 实测，占 2,054 条间接调用的 65%）与 37 条 0 实参间接调用，
     应作为第一步。
   - **函数/代码块模型层**（GCC `-freorder-blocks-and-partition` 产生的 hot/cold 拆分）：
     是 4 条 `%RSP.entry` 冷块的真正根因，也是后面 `invoke`/`landingpad` 的前置条件；中等成本、
     中等风险，建议第二步。
   - **`invoke`/`landingpad` 结构化层**：语义保真度最高（异常边进入 CFG），但改 CFG、改边界模型，
     风险和工作量最大；等前两层稳定、且有小型 C++ 语料可对照后再做。
   - **虚表全局重建/去虚化**：hexx64 的虚表 `typeinfo` 槽全为 0（RTTI 基本关闭），类名/继承关系
     无法恢复；只能恢复"槽表 + 方法集合"。收益主要是类型化与可读性，不是当前 IR 正确性的瓶颈。
4. **paper/ 里没有专门讲 C++ 虚表/异常恢复的论文**。最相关的是 van Emmerik 2007 博士论文的
   §6.3（虚拟调用目标分析：SSA + 值集分析、按 VT 比较恢复类层次、函数切分）和 EFACT 2024
   （C++ mangled 外部函数原型恢复，覆盖 libstdc++/glibc 这一类；`qalloc_or_throw` 这种应用私有
   符号不在它的库字典里，仍要靠 hints/调用者证据）。其余是 C++ 类恢复的
   **相关工作**（OOAnalyzer / MARX / DeClassifier / RECLASSIFY，见 RecStruct 的相关工作节）以及
   landing pad 作为函数种子的 Datalog Disassembly。外部最值得读的是 DIMVA 2024 的 EICFG
   （异常感知的过程间 CFG）。
5. **开源项目结论**：值得"读/移植算法"的是 libcxxabi 的 `cxa_personality.cpp`（LSDA 解析的
   事实标准）、LLVM `EHStreamer.cpp`（LSDA 生成侧）、EFACT（mangled 外部原型思路，有公开仓库）；
   **不值得集成**的是 OOAnalyzer（32 位 MSVC 为主）、MARX（依赖 Pin/VEX 动态执行 + IDA 导出）、
   Rizin（虚表支持很基础，只适合交叉验证）、EICFG 的 660 MB artifact（思路可借，工具链不通）。

## 2. clang / Itanium ABI 在 LLVM IR 里怎么表示

以下均用本机 LLVM 22.1.0 的 clang 22 实际生成（`-S -emit-llvm -O0 -fno-discard-value-names`）。

### 2.1 虚函数：vptr → vtable → 槽 → 间接调用

源码 `struct Base { virtual int f(int); virtual ~Base(); int x; }; int call(Base *b, int v){ return b->f(v); }`：

```llvm
%vtable = load ptr, ptr %b, align 8      ; 对象偏移 0 处的 vptr
%vfn = getelementptr inbounds ptr, ptr %vtable, i64 0   ; 第 0 个虚函数槽
%2 = load ptr, ptr %vfn, align 8          ; 槽里的函数指针
%call = call noundef i32 %2(ptr noundef nonnull %b, i32 noundef %v)  ; this 是第 0 实参
```

类有定义时 clang 还会生成虚表与 RTTI 全局：

```llvm
@_ZTV4Base = constant { [5 x ptr] } { [5 x ptr]
  [ptr null, ptr @_ZTI4Base, ptr @_ZN4Base1fEi, ptr @_ZN4BaseD1Ev, ptr @_ZN4BaseD0Ev] }
@_ZTI4Base = constant { ptr, ptr } {
  ptr getelementptr inbounds (ptr, ptr @_ZTVN10__cxxabiv117__class_type_infoE, i64 2),
  ptr @_ZTS4Base }
@_ZTS4Base = constant [6 x i8] c"4Base\00"
```

Itanium ABI 的要点（反向解析时要按这个布局读）：

- 虚表对象 = `[offset-to-top, typeinfo, vfn0, vfn1, ...]`；对象的 `vptr` 指向**地址点**
  `&vtable[2]`（即 `+16`），不是表头。
- `offset-to-top` 用于 `this` 调整（多重/虚继承的次级虚表）；`typeinfo` 是 `_ZTI` 对象。
- 析构函数占两个槽：`D1`（complete）与 `D0`（deleting）；纯虚槽指向 `__cxa_pure_virtual`。
- 需要调整 `this` 的虚函数有 `_ZThn<off>_...`（非虚基调整）和 `_ZTv0_n<off>_...`（虚基调整）thunk。
- 虚继承还会生成 VTT（`_ZTT*`）和 construction vtable（`_ZTC*`）；构造/析构期间 vptr 会被反复改写，
  这是类层次恢复（MARX/DeClassifier）的主要证据。
- clang 前端**总是**发间接调用；去虚化由 LLVM 的 WholeProgramDevirt 在 LTO/`-fwhole-program-vtables`
  下用 `!vtable`/`!type` 元数据完成。普通 `-O0/-O2` IR 里没有这些元数据，所以"虚调用在 IR 里
  就是一次普通的间接调用"——这与我们 lifter 看到的一致。

**对 lifter 的含义**：虚调用的可识别形态是"两级 load + 间接调用"：
`load [obj]` → `load [vptr + 8*k]` → `call`。`obj` 就是 `this`，`k` 是槽号；槽号/目标集合可以由
二进制里的虚表事实给出，但对象的具体动态类型仍需构造点/类型信息才能证明。

### 2.2 异常：invoke + landingpad + personality + resume

源码 `try { h(); } catch (E &e) { ... }` 在 clang 22 的 IR：

```llvm
define i32 @_Z1gv() personality ptr @__gxx_personality_v0 {
entry:
  %call = invoke noundef i32 @_Z1hv()
          to label %invoke.cont unwind label %lpad
invoke.cont:
  ...
lpad:
  %0 = landingpad { ptr, i32 } catch ptr @_ZTI1E
  %exn = extractvalue { ptr, i32 } %0, 0
  %sel = extractvalue { ptr, i32 } %0, 1
  %1 = call ptr @__cxa_begin_catch(ptr %exn)
  ...
  call void @__cxa_end_catch()
  br label %return
}
```

- `invoke` 是**双后继终结符**：正常边 `to`、异常边 `unwind`。异常边不是普通 `br`，普通 CFG
  分析不会沿着它走（这正是当前 lifter 缺失的信息）。
- `landingpad { ptr, i32 }` 的第一个字段是异常对象，第二个是 selector（catch 匹配用的类型编号）。
  子句有 `catch ptr @_ZTI...`、`catch ptr null`（catch-all）、`cleanup`、`filter [n x ptr] [...]`
  （异常规格）。`landingpad` 必须是 landing pad 块的第一条非 PHI 指令，且该块只能有 unwind 前驱。
- 函数必须有 `personality ptr @__gxx_personality_v0`，否则 `invoke`/`landingpad` 无法通过验证。
- cleanup 路径（析构函数展开）用 `landingpad ... cleanup`，结尾是 `resume { ptr, i32 }`；
  LLVM 后端把 `resume` 降成 `_Unwind_Resume` 调用。catch 体里重新抛出用 `__cxa_rethrow`。
- 抛出处是 `__cxa_allocate_exception` + `store` + `invoke __cxa_throw`（`__cxa_throw` 是 noreturn，
  但仍是 invoke，因为它要经过 personality 才能找到 handler）。
- Windows/MSVC 的 funclet 表示（`catchswitch`/`catchpad`/`cleanuppad`/`catchret`）是另一套；
  本文只讨论 Linux/Itanium，因为我们的目标二进制是 ELF/x86-64。

### 2.3 二进制侧：这些 IR 对应哪些表

**(a) `.eh_frame`**

- CIE 的 augmentation `zPLR` 表示：`P` = personality 指针（编码 + 指针），`L` = LSDA 指针的编码，
  `R` = FDE 的 PC 编码。FDE 的 augmentation data 里就是该函数的 LSDA 地址。
- hexx64 的 personality 经 `0x5ff160` 处的指针槽（`R_X86_64_64` 重定位）解析到 `__gxx_personality_v0`。

**(b) `.gcc_except_table`（LSDA）**

Itanium ABI 的 LSDA 布局（GCC/clang 相同）：

```text
[LPStart encoding: u8]
[LPStart]                       ; 仅当 LPStart encoding != 0xff
[TType encoding: u8]
[TType table offset: ULEB]      ; 仅当 TType encoding != 0xff；从本 ULEB 后一字节到
                                ; type table base 的偏移；base 在最后一个条目之后
[call-site encoding: u8]
[call-site table length: ULEB]  ; 从本 ULEB 后一字节到 action table 起始的字节数
call-site entries: start, length, landing-pad, action  (四个 ULEB128)
[action table: 若干 SLEB128 对 (type-filter, next-action-offset)]
[padding]
[type table: 条目从 base 向前按负偏移索引]
```

这个顺序有两个非常容易踩的坑：

1. **TType 后面的 ULEB 是"偏移"，不是"长度"**。`type table base = ULEB 后一字节 + offset`，
   而 base 是最后一个条目的**末尾**；第 `k` 个条目在 `base - k * entrySize`。也就是说类型表
   是**倒着索引**的，不是从 ULEB 后面正向读。
2. **call-site 表 length 是"到 action table 的字节数"**，action table 紧跟在 call-site 表后面；
   `action == 0` 表示**没有 action 记录 = cleanup-only landing pad**（personality 按 cleanup 处理，
   LP 代码跑析构后 `_Unwind_Resume`），不是"没有 landing pad"。`action > 0` 是 action table 的
   1-based 字节偏移 + 1，记录在 `action_table + (action - 1)`。

用一个真实的 GCC 16 字节 LSDA 走一遍（`_Z1fi`，`try { may_throw(); } catch (...)`）：

```text
偏移 0: ff           LPStart encoding = omit（LPStart = 函数入口）
偏移 1: 9b           TType encoding = indirect|pcrel|sdata4
偏移 2: 0d           type table offset = 13；base = 3 + 13 = 16
偏移 3: 01           call-site encoding = uleb128
偏移 4: 04           call-site 表 4 字节
偏移 5: 1d 05 41 01  start=0x1d, len=5, landing-pad=0x41, action=1
偏移 9: 01 00        action 记录 1: type-filter=1（catch 类型 1）, next=0（链结束）
偏移 11: 00          对齐 padding
偏移 12-15: 00 00 00 00   type table 条目 1（base-4）= 空指针 = catch-all
```

- 这个 LSDA 对应 `landingpad { ptr, i32 } catch ptr null`（catch-all）；
- 如果 type table 条目是 `_ZTIi` 之类的指针，子句就是 `catch ptr @_ZTIi`；
- `type-filter == 0` 的记录是 cleanup；`< 0` 是异常规格 filter（负数是 filter 表的索引）。

- selector 的值由 personality 按 action 表算出：catch 命中时就是命中的 type-filter 值，正好对应
  `landingpad` 的第二个字段。
- GCC 实际发射的 call-site encoding 常见是 `0x01`（ULEB128），TType 常见是 `0x9b`
  （pcrel|indirect|sdata4，指向 GOT 里的 `_ZTI` 指针）。

**(c) 入口状态约定（x86-64 Itanium）**

- 异常对象在 `RAX`，selector 在 `RDX`（`_Unwind_SetGR`）；landing pad 代码进入时按这个约定读。
- `RSP` 是**调用点的栈指针**（不是函数入口的 RSP，也不是 CAF 的某个新值）：unwinder 把目标帧的
  寄存器恢复到调用点状态再转移控制。GCC 的 landing pad 代码因此可以直接用 `[rsp + 局部偏移]`
  访问宿主函数的局部变量，与调用点一致。
- 这解释了为什么把冷块拆成独立函数后会出现 `%RSP.entry`：它的值实际上是**宿主函数在调用点的
  RSP**，不是"未知的入口值"。

### 2.4 GCC 的 hot/cold 拆分：为什么"把 landing pad 并回宿主"没那么简单

用 GCC 13.3 `-O2` 编译下面的例子（`/tmp/cxxir/lp.cpp`）：

```cpp
extern void may_throw();
extern void sink(int*);
int f(int n) {
  int a[16]; a[0] = n;
  try { may_throw(); } catch (...) { sink(a); return a[0]; }
  return a[0];
}
```

GCC 生成：

```asm
_Z1fi:
    ...
.LEHB0:
    call may_throw@PLT
.LEHE0:
    ...
.L7:                                ; 宿主 LSDA 的 landing pad
    movq %rax, %rdi                 ; 异常对象在 RAX，直接当第 1 实参
    jmp .L2                         ; 跳到 .text.unlikely 里的冷块
    ...
_Z1fi.cold:                         ; 独立 FDE，cfi_def_cfa_offset 112
.L2:
    call __cxa_begin_catch@PLT
    leaq 16(%rsp), %rdi             ; 用的是宿主帧的 16(%rsp)
    call sink(int*)@PLT
    ...
    jmp .L1                         ; 回到宿主函数尾声
.L8:
    movq %rax, %rbx
    call __cxa_end_catch@PLT
    movq %rbx, %rdi
    call _Unwind_Resume@PLT         ; noreturn
```

结论：

1. LSDA 里指向的 landing pad 可能只是一个小桩（`mov %rax,%rdi; jmp cold`），真正的 handler 在
   **冷块**里；冷块有自己的 FDE 和 LSDA，用 `jmp` 进入，`RSP` 是宿主的帧。
2. 冷块可能**返回宿主**（`.L2 → jmp .L1`），也可能 noreturn（`.L8 → _Unwind_Resume`）。
   前者不能简单建模成 `call`（没有返回地址、且要回到宿主的某个块），必须并回宿主 CFG 才能用
   `landingpad` + 普通 `br` 表达。
3. hexx64 的 4 个冷块（`FUN_2975a` 等）是后者：0xa3c72/0xa3c7a/0xa3c82 处的三个 LP 桩（随后 `jmp`）到
   0x2979b/0x297ab/0x297bd，最终都走 `_Unwind_Resume`。它们是**共享的 cleanup 续体**，不是任何
   LSDA 的 landing pad（我扫过全部 LSDA 的 LP，没有指向 0x2975a 的），所以日志里"仅由
   .gcc_except_table 引用"的描述并不准确：它们本身是独立 FDE 的起点，被 `.eh_frame` 播种成了函数。

## 3. hexx64 实测：能恢复多少 C++ 事实

用两个一次性 Python 脚本（ELF 段表 + `.eh_frame`/LSDA 解析 + `.rela.dyn` 虚表扫描，未入库）在
`/sn640/NotDec-Exp/Bench2/hexx64.so`（4.0 MB，stripped，x86-64）上测得：

### 3.1 异常表

| 指标 | 数值 |
|---|---:|
| `.eh_frame` FDE | 8,147 |
| 带 LSDA 的 FDE | **4,238**（占 8,147 个 FDE 的 52%；若按 6,187 个提升函数粗算约 68%，两者不是一一对应） |
| LSDA 里的 call-site entry | **17,456** |
| 其中有 landing pad | **10,992** |
| 其中带 action（catch/filter） | **255**（185 个 catch、70 个 cleanup 记录） |
| action=0 的 cleanup-only call-site | **10,737** |
| 带 type table 的 LSDA | **103**（每个 1–2 项） |
| 整份二进制用到的 catch 类型过滤器 | **2 种**（类型 1：162 次；类型 2：23 次） |
| 唯一 landing pad 地址 | **7,535**（全部在自身 FDE 内） |
| 拥有 ≥1 个 LP 的宿主函数 | 1,988 |
| personality | 带 LSDA 的 4,238 个 FDE 全部是 `__gxx_personality_v0`（指针槽 0x5ff160） |

解读：

- 绝大多数是 **cleanup-only**：10,992 个带 LP 的 call-site 里只有 255 个带 action，其余 10,737 个
  `action=0`（析构函数展开，不是 catch）。真正需要 `landingpad ... catch` 的只有 185 个 call-site，
  整份二进制只用到 **2 种** catch 类型，非常小。
- 但 4,238 个 FDE 带 LSDA、17,456 个 call-site 有"可能抛出"的区间：如果要把异常边建进 CFG，
  这是覆盖一半以上 FDE 的改动，不是局部修补。
- 所有 LP 都在自身 FDE 内；4 个冷块（`FUN_2975a` 等）不被任何 LSDA 的 LP 指向，它们是独立的
  冷续体 FDE，由 LP 桩 `jmp` 进入。所以"LP 桩 → 冷续体"的结构真实存在，但冷续体不是 LP。

> **修正说明**：本文件第一版解析把 TType 后面的 ULEB 当成 type table 长度并正向读，得到
> 18,026 / 11,359 / 915 / 103。按 §2.3 的"偏移 + 倒着索引"语义重解析后是
> 17,456 / 10,992 / 255 / 2；`103` 是"带 type table 的 LSDA 数"，不是类型数。第一版的 915 是错的。
> 这个坑要进 `native_cxx_facts_test`：type table offset/负索引、`action=0` 是 cleanup 而不是无 LP。

### 3.2 虚表

| 指标 | 数值 |
|---|---:|
| 代码里 `lea` 引用的 `.data.rel.ro` 地址点 | 610 |
| 通过 `[addr-16]==0 / [addr-8]==typeinfo或0 / 槽为代码指针` 校验的虚表 | **519** |
| 虚表槽总数 | **2,915** |
| 其中指向内部函数 | 2,912 |
| 其中指向外部/PLT | 3 |
| 带非空 typeinfo 的虚表 | **0** |
| 独立 typeinfo 对象 | 4（`St9exception`、`St9bad_alloc` 等） |

解读：

- hexx64 的虚表 `[offset-to-top]=0`、`[typeinfo]=0`，**RTTI 基本关闭**（只有 4 个标准异常
  typeinfo）。所以 OOAnalyzer/MARX/DeClassifier 那条"从 RTTI/构造析构恢复类名与继承关系"的路
  在 hexx64 上走不通；能恢复的是"每个地址点有哪几个槽、每个槽指向哪个函数"。
- 519 个虚表 / 2,915 个槽足够支撑"槽号 → 候选方法集合"和"虚调用 `this` + 槽号"的标注。

### 3.3 最终 IR 里的间接调用形态

对 `/tmp/m7-hexx-hints-v3.ll` 做文本级 def-use 扫描：

| 指标 | 数值 |
|---|---:|
| 间接调用 | 2,054 |
| 两级 load + 槽偏移的"查表派发"形态 | **1,326**（65%） |
| 0 实参间接调用 | **37** |
| ≥4 实参间接调用 | 214 |

说明：65% 的间接调用在 IR 里就是"对象/表指针 → 槽 → 函数指针 → call"的形态，**虚表事实可以
直接改善它们的形状**（至少把 `this` 显式化，进一步按槽目标的方法签名补齐实参）。37 条 0 实参
里包含日志里的 6 条 `void` 尾调用；剩下的多是 `i64 %0()` 这类目标未定的情况。

## 4. 当前代码的接入点与缺口

| 模块 | 现状 | 缺口 |
|---|---|---|
| `lib/discovery/NativeEhFrame.cpp` | 解析 CIE/FDE、`zPLR` 的 `P`/`L` 只跳过不保存；每个 FDE 起点都 `addFunctionSeed(..., High)` | 保存 personality/LSDA 指针；冷 FDE 不应无条件当函数入口 |
| `include/notdec-bin2llvm/discovery/NativeAnalysis.h` | `NativeEhFrameStats` 已有 FDE/种子统计 | 缺 LSDA、虚表 facts 与报告字段 |
| `lib/core/PcodeLowererOps.cpp:881/908` | `lowerCall`/`lowerCallInd` 一律 `CreateCall`（`lowerKnownVoidCall` 先发 0 实参调用，实参完全由后续寄存器消除按 ABI 重建） | 全链路没有 `invoke`/`landingpad`/`personality`；异常边在 p-code 层就丢了 |
| `lib/passes/register/RegisterExternalShapes.cpp:1099` | `inferIndirectCallInputs` 按 `localDefinitionPrefix` 取前缀 | 纯透传/尾调用/虚调用的 `this` 都可能被漏掉 |
| `RegisterExternalShapes.cpp:438` | `localDefinitionPrefix` 的 `CallerInput` 要求函数自己把入口值当输入 | 跳板"只转发不使用"时返回 0（412 条问题的直接原因） |
| `lib/passes/register/NativeLocalRegisterSSA.cpp:589` | 调 `inferIndirectCallInputs`，结果进 `!notdec.indirect_inputs` | 没有虚表元数据参与 |
| `lib/core/NativePipelineSpec.cpp:1153` | `--semantic-hints` 已能注入外部原型/函数签名/调用点 | hints v3 没有 `qalloc_or_throw`；没有虚表/类信息入口 |
| `lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp` | 地址链常量折叠、函数指针提升 | 不识别 vptr/虚表槽 |
| `lib/passes/register/NativeRegisterDemandAnalysis.cpp` | 纯只读活跃性/被观察位 | 没有异常边；LP 入口值只能当寄存器读 |

## 5. 两个日志问题的归因（先修什么，不修什么）

### 5.1 412 个跳板调用缺 size 实参

- `FUN_29a660` 是 `call qalloc_or_throw; ret` 的本地转发函数；`qalloc_or_throw` 在 `.dynsym`
  里只有名字没有原型，当前被推成 `i64 (...)` 且 0 固定参（其他直接调用点也按变参尾参处理）。
- 跳板内部对 `RDI` 既没有本地写、也没有"使用"（只是透传给 callee），所以
  `localDefinitionPrefix` 返回 0，跳板签名 0 参，调用者的 `EDI` 自然进不了 IR。
- 修复优先级：
  1. **语义提示**（立即、零代码）：`external_prototypes.qalloc_or_throw = {fixed_args:1,
     max_return_registers:1}`（返回指针）。预期跳板得到 1 形参、412 个调用点带上 `EDI`；
     但要注意一个前提：跳板对 `RDI` 只有"透传"没有本地读，若 `MayUseEntry` 仍为 0，
     提示只会把跳板里的入口读换成 `call_in` 寄存器读，形参不会自动出现——所以建议直接做 2。
  2. **通用规则**（推荐，不依赖提示）：对"纯转发到未知外部"的跳板，用**调用者侧证据**反推：
     所有调用者在调用前都本地写了同一 ABI 前缀（`LocalDefinition`）→ 跳板应有该前缀形参。
     这样即使外部 callee 仍声明成 `i64 (...)`，跳板的尾调用也会把值放进 `RDI`，IR 的实参
     就是对的；外部原型只再影响"固定/变参槽"和返回类型的精确性。这是现有
     `inferExternalCallShapes` 的自然扩展，也能覆盖其他 SDK 私有函数。
  3. **EFACT 思路**：对 libstdc++/glibc 的 mangled 符号，用 demangler + 库声明字典自动补原型。
     但 `qalloc_or_throw` 是应用私有 SDK（`libida64.so`），字典也覆盖不到，所以它只能解决
     "标准库"那一半，私有 SDK 仍要靠提示/调用者证据。
- **虚表/异常解析对这个问题是零帮助**，不要在 C++ 方向上找答案。

### 5.2 6 个虚调用缺 `this`

- 汇编是 `movq (%rdi), %rax; jmpq *0x8(%rax)`（`FUN_215660`），IR 是
  `%1 = inttoptr(load(add(load(inttoptr(%RDI.arg)), 8))); tail call void %1()`。
- 它是**尾调用**：callee 的实参是调用者当前的寄存器状态，不是显式 operand。`%RDI.arg` 既是对
  象指针，也是 callee 的 `this`，但 IR 里没有传。
- 修复优先级：
  1. **间接尾调用输入前缀继承**（通用、推荐）：与已有的 `propagateIndirectTailCallReturns` 对称，
     把调用者的 ABI 输入前缀（至少已证实是入口值的 `RDI`）作为尾调用的实参，callee 类型按前缀
     收窄。这样 6 条 `void` 与其余 0 实参尾调用都能直接改善。
  2. **虚表识别**：确认"两级 load + 槽偏移"后，强制 `this` 为第 0 实参、记录槽号；如果槽的候选
     目标只有一个（或目标函数已有 shape），可进一步补齐后续实参。注意这是**形状增强**，不是
     去虚化（对象动态类型未必可证）。
  3. **语义提示**：`callsites[]` 的 `indirect.params` 已经能钉死单个调用点；适合作为兜底。

## 6. 落地方案（分层，按风险/收益排序）

### 阶段 A：C++ 事实层与调用形状（建议先做，1–2 天）

目标：不改 IR 结构，只把二进制里已有的 C++ 事实变成可查询的 facts + 元数据，并修两类调用形状。

1. **扩展 `.eh_frame` 解析**（`lib/discovery/NativeEhFrame.cpp`）：
   - `CieInfo` 增加 `Personality`、`LsdaEncoding`；`parseCie` 的 `P` 分支保存指针（当前只 skip），
     `L` 分支保存编码（当前只读一个字节丢弃）。
   - `parseFde` 解析 FDE augmentation 里的 LSDA 指针，存入 `NativeEhFrameFdeInfo {PcBegin, PcEnd,
     Lsda, Personality}`；统计 `LsdaFdeCount`、`PersonalityCount`。
   - 保留现有 `addFunctionSeed` 行为不动（阶段 B 再改），避免一次改动太多。
2. **新增 LSDA 解析器**（建议 `lib/discovery/NativeLsda.cpp`）：
   - 解析 header、LPStart、type table、call-site table、action table；
   - 归一化为 `NativeLsdaInfo {FunctionStart, LpStart, CallSites[{Begin, End, Lp, Action,
     TypeIndex}], Types[]}`；LP 地址 = `LPStart + lp`；
   - 校验 LP 落在可执行段、call-site 落在函数 FDE 内；跨 FDE 的 LP 单独标记（`CrossFde`）。
   - 参考实现：libcxxabi `src/cxa_personality.cpp`（消费侧）、LLVM `EHStreamer::emitExceptionTable`
     （生成侧）。编码细节（pcrel/indirect/sdata4/uleb128）照抄它们的 switch。
3. **新增虚表扫描**（建议 `lib/discovery/NativeVTable.cpp`）：
   - 输入：`.data.rel.ro` 的 `SHT_RELA`（`R_X86_64_RELATIVE` 的 addend 即目标 VA）+ `.text` 范围；
   - 候选地址点：代码里的 `lea` 常量（可通过 Sleigh/反汇编或 IR 的 `inttoptr` 常量收集）；
   - 校验：`[A-16] ∈ {0} ∪ 负偏移`、`[A-8]` 为 0 或 `.data.rel.ro` 里的 typeinfo、`[A..]` 为代码指针；
   - 产出 `NativeVTableInfo {AddressPoint, OffsetToTop, TypeInfo, Slots[{Index, Target, IsExternal}]}`；
     typeinfo 存在时解析 `_ZTS`/`__si_class_type_info`/`__vmi_class_type_info` 的基类链。
   - hexx64 的实测说明：RTTI 可能全空，扫描器必须能在 `typeinfo=0` 时工作。
4. **facts 报告与元数据**：
   - `NativeReport.cpp` 增加 `cxx:` 段（LSDA 数、call-site 数、LP 数、catch 类型数、虚表数、槽数、
     无 RTTI 虚表数）。
   - IR 侧先只加元数据（不改结构）：
     - 函数：`!notdec.cxx.lsda = !{i64 <lsda>}`、`!notdec.cxx.personality = !{ptr @__gxx_personality_v0}`；
     - 调用点：`!notdec.cxx.ehtable = !{i64 <lp>, i64 <action>, i64 <typeIndex>}`；
     - 间接调用：`!notdec.cxx.vtable = !{i64 <slot>}`；仅当 vptr 是常量（构造点）时再附
       `addrPoint`。槽的候选目标要按"所有已知虚表的第 slot 槽"取并集，调用点上通常不知道
       具体是哪一个地址点。
   - 元数据在 `final-cleanup` 里按需保留/清理；不要让它影响 `llvm-as`/verify。
5. **调用形状修正**（`RegisterExternalShapes.cpp` + `NativeLocalRegisterSSA.cpp`）：
   - a. 间接尾调用：把调用者入口 ABI 输入前缀（`MayUseEntry` 与 `ForwardedEntry` 证据）并入
     `!notdec.indirect_inputs`；callee 类型按前缀生成。对称于已有的返回槽继承。
   - b. 虚调用：识别"`load [x]` → `load [vptr + 8k]` → `call`"后，强制 `x` 为第 0 实参；
     若"所有已知虚表的第 k 槽"的目标集合只有一个内部函数，用该函数的 shape 补齐后续实参
     （仅当 shape 已稳定；这是形状增强，不是去虚化）。
   - c. 跳板/未知外部：给 `inferExternalCallShapes` 增加"调用者侧前缀"证据（见 §5.1），
     仅对"单块 + 单 tail call/jmp + 无其他副作用"的纯跳板启用，避免误伤。
6. **测试**：
   - 新增 `tests/native_cxx_facts_test.cpp`：用合成的 `.eh_frame`/LSDA/虚表字节测解析（正例/负例：
     LPStart 省略、TType omit、action 链、typeinfo=0、跨 FDE LP）；
   - 扩展现有 `native_register_demand_test.cpp` / `native_register_interface_test.cpp`：虚调用
     `this`、间接尾调用前缀、跳板前缀；
   - 轻量验收：`ninja -C build native_cxx_facts_test native_register_demand_test
     native_register_interface_test`；`fortune` 双架构 reads 不回归；hexx64 只出 facts 报告，
     不要求 reads 下降（先看报告数字是否与 §3 一致）。

### 阶段 B：函数/代码块模型（2–4 天）

目标：解决 GCC hot/cold 拆分导致的"冷块被当独立函数、`%RSP.entry` 无法解释"。

1. **分类 FDE 起点**（在 `NativeEhFrame`/`NativeAnalysis` 里）：
   - `SourceEntry`：有符号/被调用/被取址/有正常前驱；
   - `ColdPartitionOf(host)`：同一函数的热/冷拆分（GCC 的 `.text.unlikely` + `jmp` 进入 +
     共享同一帧布局；可用 `.eh_frame` FDE + LSDA 的 call-site/LP 关系 + 直接 `jmp` 前驱判定）；
   - `SharedCleanup`：被多个宿主/多个 LP 桩 `jmp` 进入、以 `_Unwind_Resume` 结束、无正常返回；
   - `LandingPadStub`：宿主 LSDA 的 LP，体是 `mov %rax,...; jmp`。
2. **单宿主冷块并回宿主**：
   - 扩展现有 `foldEhFrameOnlyBranchTargets`：从"仅条件分支 + eh-frame-only"放宽到
     "单宿主 + 无条件 `jmp` + 冷 FDE + 目标块不构成真实函数入口"；
   - 并回后保持 `preserveRangeOrder`，让冷块排在宿主 block 之后；`%RSP` 在冷块入口取
     "宿主在对应 LP 桩处的 RSP"（阶段 A 的 LSDA 事实给出桩地址；桩处的 RSP 由栈帧分析给出）。
3. **共享 cleanup 保持独立，但显式化隐藏约定**：
   - 给这类函数增加隐藏形参 `(i64 exn, i64 sel, i64 frame)`（或只加实际用到的）；
   - 宿主 LP 桩调用它：`call @cold_cleanup(exn, sel, frame); unreachable`；
   - 函数体里 `%RSP.entry` 的读替换为 `frame` 形参，`RAX`/`RDX` 入口读替换为 `exn`/`sel`；
   - 这是 4 条 `%RSP.entry` 的直接修复，且不引入 `invoke`。
4. **不做什么**：
   - 不把"无条件 `jmp` 到真实函数"的尾调用误合并（要求目标冷块以 `_Unwind_Resume`/noreturn
     结束，或所有前驱都来自同一函数且目标是冷段）；
   - 不合并多宿主共享块（会破坏调用者约定）。
5. **验收**：
   - 生成一个小型 C++ 语料（g++ 13 `-O2`，含单宿主/多宿主 cleanup、catch、析构），对照反汇编
     检查合并/参数化后的 IR；
   - hexx64：`--register-read-audit` 的 4 条冷块 `%RSP.entry` 应消失，`FUN_cf5c0` 那条保留；
   - `llvm-as` + `opt -passes=verify`；不得新增 unknown/poison。

### 阶段 C：`invoke`/`landingpad` 结构化（1–2 周，前置 B）

目标：把 LSDA 的异常边真正建进 CFG，让 landing pad 代码可达、可分析。

1. **新 pass** `cxx-eh-rewrite`（建议放在 `register-interface-rewrite` 之后、`final-cleanup` 之前，
   作为可独立 `--start-stage` 的 stage）：
   - 只处理"LP 与 call-site 在同一函数内"的情况（阶段 B 合并后的宿主）；
   - 对 LSDA call-site 覆盖的 `call`：`CallInst` → `InvokeInst`，正常边指向原后继，
     异常边指向新建/复用的 LP 块；
   - LP 块首插 `landingpad { ptr, i32 }`，子句按 action 表生成：
     `catch ptr @_ZTI...`（type table 解析出的全局）、`catch ptr null`、`cleanup`、`filter`；
   - 把 LP 块入口的 `RAX`/`RDX` 寄存器读替换为 `extractvalue`；`RSP` 用所有 invoke 前驱的
     RSP 值做 PHI（若不可证则跳过该函数，保守保留现状）；
   - cleanup LP 结尾用 `resume`（或 `call _Unwind_Resume + unreachable`）；catch 体保留
     `__cxa_begin_catch`/`__cxa_end_catch`；
   - 给函数加 `personality ptr @__gxx_personality_v0`。
2. **共享 cleanup 的 LP**：LP 块里 `call @cold_cleanup(exn, sel, frame)` + `unreachable`
   （阶段 B 的函数），不要强行把冷块并进宿主。
3. **约束/风险**：
   - `landingpad` 块只能有 unwind 前驱；如果 LP 块还有正常前驱，先拆一个纯 LP 桩块；
   - LLVM 的 EH IR 会限制部分优化/代码移动，IR 体积和编译时间会上升（hexx64 当前 113 s 基线，
     要单独测）；
   - `llvm-as`/`verify` 只保证结构合法，语义正确性必须对照 GCC 源码/反汇编手工核查；
   - 不建议把 17,456 个 call-site 全部一次性转 `invoke`：先只转有 action 的 255 个（其中 185 个
     catch），再评估 10,737 个 cleanup-only 的是否值得（它们主要影响分析精度，不影响 reads）。
4. **验收**：
   - 小型 C++ 语料：`try/catch`、`catch(...)`、析构 cleanup、嵌套 catch、rethrow；
     对照 clang 的 IR 形态检查（不要求逐字相同）；
   - `opt -passes=verify` + 手工抽查 20 个函数；
   - hexx64：先只跑 `cxx-eh-rewrite` 的子集（例如 50 个函数）确认 IR 形态，再全量。

### 阶段 D：虚表类型化/去虚化（可选，视需要）

1. 把 519 个虚表地址点变成 IR 里的 `@notdec.vtable.<addr>` 常量（或仅保留元数据，避免与二进制
   布局冲突）；
2. 槽 → 方法函数映射；用方法函数已有的 shape 给间接调用补类型；
3. 仅在**可证**时去虚化：
   - 构造点把某个虚表地址 `store` 到对象偏移 0（常量 vptr），或
   - 某槽在所有虚表里只出现一个实现（且没有外部/未知虚表），或
   - RTTI 存在且类型可证；
   不要做"按唯一实现猜测"的投机去虚化（不 sound）。
4. hexx64 的 RTTI 为空，阶段 D 对它主要是"槽号/目标集合"标注；Bench2 的 libicu（C++、带 debug）
   更适合验证类名/继承恢复。

## 7. 对 IR 质量的收益/风险评估

| 工作项 | hexx64 直接影响 | IR 保真度 | 风险/成本 | 建议 |
|---|---|---|---|---|
| LSDA/虚表 facts + 报告 | 无 reads 变化 | 中（可查询、可标注） | 低 / 1–2 天 | **先做** |
| 间接尾调用输入前缀 | 6 条 + 其余 0 实参尾调用 | 高（尾调用语义） | 低 | **先做** |
| 虚调用 `this`/槽号 | 1,326 条查表型调用 | 中高 | 低 | **先做** |
| 跳板/未知外部前缀 | 412 条 thunk 调用 | 高 | 低–中 | **先做**（或先用 hints） |
| 冷块并回/共享 cleanup 参数化 | 4 条 `%RSP.entry` | 高（隐藏约定显式化） | 中 / 2–4 天 | 第二步 |
| `invoke`/`landingpad` | 4,238 个 LSDA 函数、17,456 个 call-site | 最高（异常边） | 高 / 1–2 周 | 第三步 |
| 虚表全局/去虚化 | 519 虚表、1,326 调用 | 中（可读性/类型） | 中 | 可选，最后 |

**一句话建议**：先把"事实 + 形状"做掉（阶段 A），它能立刻改善 1,326+412 条调用且几乎不碰
三阶段架构；再用阶段 B 解决 4 条冷块读和函数边界；`invoke`/`landingpad` 是语义保真度的正确
长期方向，但不应该作为第一刀——它需要阶段 B 的块模型和一套 C++ 回归语料兜底。

## 8. paper/ 里的 C++ 相关论文

先说明：`paper/lifting-and-register-elimination.md` 的收录范围明确排除了类型恢复/结构体恢复，**没有专门讲 C++ 虚表或
异常恢复的论文**。逐篇看下来，相关的是：

| 论文 | 与 C++ 的关系 | 核心思路 | 对本项目的价值 |
|---|---|---|---|
| [van Emmerik 2007, SSA for Decompilation](../paper/references/2007-van-emmerik-ssa-for-decompilation.pdf) | **§6.3 Virtual Function Calls** 是全文唯一的 C++ 专节 | 用 SSA + 值集分析（value-set）解析间接调用目标；按 VT 指针比较恢复类层次；间接目标可能落在函数中间，用函数切分处理；"null-preserved pointers" 处理偏移指针的空性；目标集合不精确时正确性无法保证 | **最值得读**。它的"目标集合 + 函数切分 + 保守正确性"正是我们虚表/间接调用要用的框架；SSA 降低别名难度这一点与我们的 range SSA 方向一致 |
| [EFACT 2024](../paper/references/2024-efact-external-function-completion.pdf) | C++ mangled 外部函数原型恢复（含隐式 `this`、模板特化） | LLVM Demangler + MFC 算法 + 从头文件 AST 生成的库声明字典（Dict）+ 逐调用点 VPC | **直接可用**。`qalloc_or_throw` 这类应用私有符号不在字典里，但标准库（libstdc++/glibc）那一半可以用同样思路自动化；`this` 参数恢复也对虚调用有用 |
| [RecStruct 2026](../paper/references/_other/2026-recstruct-nested-struct-types.pdf) | 只在 related work 里提到 C++ 类恢复 | 指出 OOAnalyzer/MARX/DeClassifier 是类语义恢复，RecStruct 只做 C struct | 线索价值：要找 C++ 类恢复就读这三篇 |
| [Datalog Disassembly 2020](../paper/references/_other/2020-datalog-disassembly.pdf) | landing pad 作为初始遍历目标 | 把异常信息段里的 landing pad 地址加入 seed，保证异常处理代码被发现 | 与我们"用 LSDA 补函数/块"直接相关，但只到发现层，不做 IR 异常边 |
| [Refining Indirect Call Targets 2021](../paper/references/_other/2021-refining-indirect-call-targets.pdf) | 虚表作为 future work | 全局区域划分 + 指针分析精化间接调用目标；作者认为 vtable 可在只读数据里建内存块、vptr 在对象开头 | 间接调用目标分析的参考；它没做 C++，正好是我们的增量 |
| [No Bit Left Behind 2026](../paper/references/_other/2026-no-bit-left-behind-brute-force-lifting.pdf) | 只把 vtable/RTTI 当只读数据链接进宿主 | 提升后的代码仍访问原二进制的只读数据 | 提醒：虚表/RTTI 是数据布局的一部分，重建时不能破坏原地址 |

结论：**paper/ 里没有可以直接照搬的 C++ EH/虚表方案**；van Emmerik §6.3 给的是"目标集合 +
函数切分"的方法论，EFACT 给的是"外部原型"的工程路径，其余是线索。

## 9. 外部论文与开源项目评估

### 9.1 外部论文

| 工作 | 思路 | 是否值得用 |
|---|---|---|
| **EICFG: Exceptional Interprocedural Control Flow Graphs for x86-64 Binaries**（DIMVA 2024，Bockenek/Verbeek/Ravindran） | 从 `.eh_frame`/LSDA 恢复 landing pad，给传统 CFG 加"栈展开、帧清理、try/catch"边，得到异常感知的 ICFG；指出 IDA/Ghidra/Binja 只做过程内 EH，不能回答"哪些异常能到达这个 LP" | **最值得读/借鉴算法**。它的目标正是我们阶段 C 的 CFG 侧；但 artifact 是 660 MB 的匿名 Zenodo 包，工具链/IR 不同，不建议直接集成。后续 SCAM 2026 "Abstract Interpretation for Exception-Aware Function Summaries" 把函数摘要扩成 `{returns, throws(τ)}`，可作为"调用点是否可能抛出"的摘要模型参考 |
| **MARX**（NDSS 2017） | 用 Pin/VEX 动态执行 + IDA 导出，按构造/析构期间的 vptr 覆写分组恢复类层次，并解析虚调用 | 方法可读，但**依赖动态执行和 IDA**，不适合静态 lifter；不建议集成 |
| **DeClassifier**（AsiaCCS 2019） | 针对优化后的二进制，用构造/析构分析恢复继承关系（处理构造函数内联/消除） | 思路可读；无公开代码（据我所知），且偏 MSVC；不建议集成 |
| **RECLASSIFY**（信息安全学报 2024） | IDA + 静态污点 + vftable/vbtable 覆写序列，声称支持 Itanium ABI（80% 召回/97.5% 准确） | 中文文献，工程细节可参考；原型不公开，不建议集成 |
| **OOAnalyzer**（Pharos/CMU SEI，GitHub） | Prolog 规则 + ROSE，从构造/析构/vftable 推 C++ 类、方法、对象 | **32 位 MSVC/PE 为主**，对 x86-64 Itanium 不适用；规则思想可读，不建议集成 |
| **Let Me Unwind That For You**（NDSS 2023） | 利用 EH 做后向边劫持（CHOP），分析 LSDA/landing pad 的可达性 | 安全视角，不是恢复；可读其 LSDA 处理，但不是主线 |
| **Exploiting the Hard-Working DWARF**（WOOT 2011） | `.eh_frame` 的 DWARF 字节码是事实上的图灵完备解释器；强调 strip 后仍在 | 提醒：EH 信息是二进制里可靠的一等公民，值得当 facts 解析 |

### 9.2 开源项目

| 项目 | 能提供什么 | 结论 |
|---|---|---|
| **libcxxabi `cxa_personality.cpp`** | `__gxx_personality_v0` 的完整 LSDA 解析：header、type table、call-site、action、selector 计算 | **最值得移植/对照**（Apache-2.0 with LLVM exception）。我们的解析器应逐条对照它的 `readEncodedPointer`/`parseEXRTable` 逻辑 |
| **LLVM `EHStreamer.cpp` / `DwarfCFIException.cpp`** | LSDA 生成侧：LPStart 省略规则、type table/action table/call-site 编码、`zPLR` 发射 | 用于反向验证我们的解析（生成→解析 round-trip 测试） |
| **LLVM `libgcc`/`libunwind`** | FDE/CFI 的运行时解析、`_Unwind_*` 约定 | 只读参考；我们已有 `NativeEhFrame`，不需要引入运行时 |
| **EFACT**（github.com/Stephen-lei/EFACT） | mangled 外部函数声明恢复、库字典生成（Clang AST dump）、`this` 参数 | **值得试**：先用它的字典思路补 libstdc++/glibc；私有 SDK 仍靠 hints。注意它面向 x86-64/ELF，和我们的输入匹配 |
| **GTIRB / ddisasm** | 已集成到我们的 discovery；它把 landing pad 当地址种子，但不建 IR 异常边 | 继续用于 CFG facts；不要指望它给 EH IR |
| **Rizin**（`av`/`avr`、`analysis.cpp.abi`） | 基础虚表/RTTI 解析，支持 MSVC/Itanium 的部分布局 | **只适合交叉验证**；官方文档自述"very basic, only inspect parsed tables" |
| **Ghidra** | demangler、RTTI/虚表分析、EH 的 LP 识别（过程内） | 参考/交叉验证；不作为库依赖（体量大、许可证/集成成本高） |
| **OOAnalyzer / MARX / DeClassifier** | 类恢复 | 均不适合我们的 Itanium x86-64 静态场景；读论文即可 |
| **EICFG artifact**（Zenodo 7601354） | 异常感知 ICFG 的实现/数据 | 660 MB，工具链不通；读论文 + 借算法，不集成 |

## 10. 语义提示（AI 交互）需要新增的 C++ 入口

现有 `--semantic-hints` 已有 `external_prototypes` / `functions[].signature` / `callsites[]`。
针对 C++ 建议补三类（都可选，保持向后兼容）：

```json
{
  "external_prototypes": {
    "qalloc_or_throw": { "fixed_args": 1, "max_return_registers": 1 }
  },
  "classes": [
    { "name": "Base", "vtable": "0x5ef4c8", "bases": [], "methods": [
        { "slot": 0, "symbol": "_ZN4Base1fEi", "params": ["this","int"], "returns": ["int"] } ] }
  ],
  "callsites": [
    { "caller": "FUN_215660", "indirect": true, "occurrence": 0,
      "vtable_slot": 1, "this": {"register":"RDI","width":64},
      "params": [{"register":"RDI","width":64}] }
  ]
}
```

用途：AI/用户可以只补"二进制里确实没有"的类布局/虚表槽/虚调用签名，而不必改代码；
这与项目"命令行人工接口输入语义"的目标一致。优先级低于阶段 A 的自动事实解析，但可以作为
阶段 A 的兜底和阶段 D 的输入。

## 11. 开放问题

1. **LP 入口的 `RSP` 建模**：并回宿主后，LP 块的 `RSP` 应取"对应 invoke 处的 RSP"；多个 invoke
   的 RSP 不同时需要 PHI。GCC 通常在函数内保持 RSP 固定，但不能假定；需要在小语料上验证。
2. **共享 cleanup 的调用约定**：`(exn, sel, frame)` 是否足够？是否还有 `RBX`/`R12` 等被宿主
   保存的寄存器在冷块里被使用（GCC 可能依赖 callee-saved 寄存器跨 LP 存活）？需要在反汇编里
   统计冷块入口实际读的寄存器集合，再决定隐藏形参。
3. **异常边与寄存器活跃性**：`invoke` 的 unwind 边会让 `MayBeDefined`/`LiveOut` 分析看到
   额外路径；阶段 C 需要决定是否把异常边纳入活跃性（保守做法：异常边只贡献 LP 入口的
   `RAX`/`RDX`/`RSP`，不贡献普通寄存器）。
4. **LLVM 优化与 EH**：`invoke` 会阻止部分优化；是否在 EH 重写后只跑 `verify` 不跑
   InstCombine/BDCE，避免 EH 结构被改坏？建议先按 §6 放在 `register-interface-rewrite` 之后、
   `final-cleanup` 之前；若实测发现优化改坏 EH，再把它移到 `final-cleanup` 之后作为最后一个
   可选 stage。
5. **MSVC/PE**：本规划只覆盖 Itanium/ELF；如果以后要支持 Windows，funclet 表示
   （`catchswitch`/`catchpad`）是另一套，不能复用这里的 LSDA 逻辑。

## 12. 参考命令（供后续工单使用）

```bash
# 构建
cmake --build build --target notdec-native-llvm native_cxx_facts_test -j4

# 小 C++ 语料（GCC hot/cold + clang IR 对照）
g++ -O2 -S /tmp/cxxir/lp.cpp -o /tmp/cxxir/lp.gcc.s
/sn640/NotDec/llvm-22.1.0.obj/bin/clang++ -S -emit-llvm -O0 /tmp/cxxir/eh.cpp -o /tmp/cxxir/eh.ll

# hexx64 facts/回归（沿用现有快照与分级验收）
build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so \
  --start-stage local-register-ssa -o /tmp/cxx-a.ll
/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/cxx-a.ll -o /tmp/cxx-a.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/cxx-a.bc -o /dev/null
build/bin/notdec-native-llvm /tmp/cxx-a.ll --register-read-audit
```

## 13. 状态

仅调研与规划，未修改代码。等待确认优先级后再拆工单（建议先 A：facts + 形状修正）。
