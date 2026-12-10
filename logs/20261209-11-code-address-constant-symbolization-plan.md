# 代码地址常量误符号化（ptrtoint @FUN 当立即数）问题描述

## 原始 prompt

```text
ptrtoint (ptr @FUN_2000 to i64) 被当常数 8192（BUFSIZ）使用 这一块是哪里的代码逻辑的问题？思考一下怎么改进，规划一下吧
```

背景：用 fortune 源码（Debian `fortune-mod 1:1.99.1-7.3build1`，与
`Bench2/rootfs/usr/games/fortune` 的 DWARF `DW_AT_comp_dir`/`DW_AT_decl_line`
逐项对应）对照 lifted IR 时发现，`display` 的
`fgets(line, sizeof line, ...)`（源码 `fortune.c:1621`，`line[BUFSIZ]`）在
最终 IR 里变成了 `fgets(..., i64 ptrtoint (ptr @FUN_2000 to i64), ...)`，
`main` 里两处 `__sprintf_chk` 的对象大小参数同理。本文件仅描述该问题。

## 证据链（fortune x86_64，Bench run `20261209-bench2large-fortune-6134bc2`）

1. 二进制侧：`llvm-objdump -d` 显示四处 `movl $0x2000, %edx/%esi`
   （0x2896、0x2f0e 在 `main`，0x50ea、0x5326 在 `display`），即纯立即数
   8192（BUFSIZ），不是取址。`0x2000` 恰好是 `.init` 段起点函数
   （`FUN_2000`，即 `_init`/frame_dummy 运行时胶水）的入口 VA。
2. Stage 快照侧：`000-instcombine-after.bc` 里已有四处
   `store i64 ptrtoint (ptr @FUN_2000 to i64), ptr @RDX/@RSI`，说明符号化
   发生在 p-code 提升阶段、寄存器全局阶段就已存在；后续 range SSA 的按位
   拆分/拼装（`and` 高位掩码 + `zext` 低位 + `or`）只是忠实传播并放大了
   文本出现次数（最终 7 处），InstCombine 不会把 `ptrtoint @FUN` 折回整数
   （它是合法不透明常量表达式），verify/audit 也不检查数值同一性。
3. 影响范围：对现有产物做 `ptrtoint (ptr @FUN_…` 计数，coreutils smoke-14
   每个 case 都有（echo 8、ls 209、tail 139 等），但抽查 echo 显示其中
   大部分是合法取址（如 `atexit(close_stdout)` 的 `lea` 被拼装回整宽后
   传参，stage0 快照中为 `store i64 ptrtoint (ptr @FUN_4ef0 to i64), ptr @RDI`）。
   与立即数碰撞的占比未做分类统计。

## 根因定位

符号化逻辑在 `lib/core/PcodeLowererOps.cpp:70-80` 的
`PcodeLowerer::read()`：

```cpp
if (varnode.Space == "const") {
  if (varnode.Size == pointerByteSize()) {
    if (llvm::Function *function = functionForCodeAddress(varnode.Offset)) {
      return Builder.CreatePtrToInt(function, type);
    }
  }
  return ConstantInt::get(...);
}
```

判据纯数值：任何 8 字节 const 只要数值等于某个已知函数入口就被实体化为
`ptrtoint @function`，不区分该 const 在机器指令里是地址型（`lea` 的
rip 相对目标、函数指针的物化）还是纯立即数（`movl $imm`）。sleigh 把
两者都呈现为 `(const, 宽度=指针宽)` varnode，`read()` 在用途未知时无法
区分。函数地址的取得见 `functionForCodeAddress()`
（`lib/core/PcodeLowererOps.cpp:131-145`）：按数值在
`Config.CodeAddressTargets` 中查名，再取同名 `Function`（不存在则建声明）。

该符号化是 2026-09-15 有意引入的（见
`logs/archive/20260915-02-native-address-taken-function-preservation-plan.md`）：
裸整数会让 address-taken 函数在 GlobalDCE 时失去引用而消失（wrk 的
`pthread_create(..., 42448)`，该计划后定义数由 39 增至 78），且签名重写时
`redirectAddressTakenUses()`
（`lib/passes/register/RegisterSignatureRewrite.cpp:1065`）使 `ptrtoint`
跟随新函数对象。

`CodeAddressTargets` 的构建在 `tools/notdec-native-llvm.cpp:1008-1023`
（`buildConfirmedModule`）：只排除了 PLT 桩与 PC thunk，没有排除运行时
函数。20260915-02 计划原文写明不保留 `_start`/`init`/`fini`/`frame_dummy`
等 runtime glue；判据 `isNativeRuntimeFunction()`
（`lib/discovery/NativeAnalysis.cpp:463`：名字在运行时集合中，或入口落在
`.init`/`.fini`/`.plt*` 段内）被 `planNativeCallTargets` 在
`--skip-runtime` 时用于收窄 `Direct`，但构建 `codeAddressTargets` 的循环
没有套用它；bench 路径不带 `--skip-runtime` 时 `Direct` 本就包含
`FUN_2000`。

## 语义后果

- 被误符号化成运行时入口的立即数：链接成可执行文件后 `@FUN_2000` 的实际
  落点几乎不可能恰在 0x2000，`fgets` 的 size 参数等会变成巨大地址值，
  语义被静默篡改（与 Arch2 §8 对 poison 的警惕同类，文本合法但数值错误）。
  现有 native-fortune 回归只做到 `llvm-as` + `opt -passes=verify` + 残留
  审计，不链接执行，因此该后果不被现有检查覆盖。
- 合法取址保持 `ptrtoint @FUN` 的形态：运行时值是链接后地址，与原程序在
  PIE 下运行时的"基址+VA"仍是同一函数指针身份，模块内自洽。
