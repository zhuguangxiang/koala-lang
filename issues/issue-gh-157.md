# gh-157. 逃逸分析落地：接入 pass 流水线并实现标量替换/栈分配/写屏障消除

← 返回 [问题索引](issues.summary.md)

- [x] 步骤 0：接入流水线（2026-12-24）——ir.h 补 `KlrInsn.escape`/`KlrParam.escape` 字段（创建时默认 GLOBAL）、cmd.h 补 `enable_escape`/`DUMP_ESCAPE`、koalac 补 `--enable-escape`/`--dump=escape`、CMake 列入 escape.c、`kl_ssa_opt` 之后 isel 之前调用 `kl_escape_pass`；lit 748 过 + C 18/18，`-g` 抑制生效
- [x] 步骤 1：正确性验证（2026-12-24）——`test/test-ir/test_escape.kl` golden 全过（局部读写 / return / 存全局 / 字段存储 / 跨函数传播 / 元组 / print / 身份比较 / phi 逃逸与不逃逸 / 可变与不可变函数值）；闭包捕获局部变量语言未实现、yield/协程需 std 暂缓（未建模 op 默认 GLOBAL 保守）
- [x] 步骤 2：类对象标量替换 pass（2026-12-24，`src/parser/opt/sroa.c` + `include/parser/sroa.h`）——NONE 且仅经不可变局部槽按常量标量字段（int/float/bool）读写的对象，拆为每字段一个可变局部槽（在分配点零初始化/构造器常量默认值初始化），字段读写改 move、读结果替换为槽，删除 OP_NEW / 平凡 `__init__` 调用 / 对象槽；`--dump=sroa-ir` 打印替换后 IR；lit `test_sroa.kl`（golden）+ `test-run/test_sroa.kl`（4 种开关组合运行）全过，debug 750 + C 18/18
- [x] 步骤 2b：元组标量替换（2026-12-24）——`OP_BUILD_TUPLE` 不逃逸且仅常量下标标量读 → 每个被读元素在构造点建不可变快照槽（SROA），变参形式跳过；全常量元组折叠（const-copy-prop + SCCP，含嵌套）属常量传播收益、常量元组非分配点无逃逸判定，已拆至 [gh-159](issue-gh-159.md)。escape+sroa 移到 inline 之后 / optimize 之前，sroa 改过的函数自跑 const-copy-prop+DCE 兜底（修复 `--ssa --enable-escape` 下 isel 双常量断言崩溃）；重做 `test_sroa.kl` 基线 + `sroa_default_mul` 崩溃回归
- [ ] 步骤 3：栈上分配（可选）——新增 `OP_NEW_STACK`（或指令标志位），解释器与 JIT 支持帧内分配；GC 标记跳过回收但扫描字段，写屏障与 CMS 并发标记确认；含协程挂起点的函数不做
- [ ] 步骤 4：跨函数细化——利用参数逃逸结论细化调用点实参判定；与 inline pass 排序配合（先内联再分析）
- [ ] 步骤 4a：native 逃逸摘要——**机制已落地（2026-12-24）**：`@noesc(id1, id2, ...)` 注解（须与 `@native` 或 `@intrinsic` 组合；id 必须是入参名否则报错；int/uint/float/bool/enum 标量入参报 warning 且不标记）→ `FuncSymbol.noesc_params` → `KlrParam.noescape`（同模块）/ `KlrExtFunc.noesc_mask`（跨模块经 .klc 注解通道往返）→ escape.c 对 opaque 调用的 noesc 实参不升 GLOBAL；只读 opcode（`OP_LEN/OP_HASH/OP_PRINT`）建模、参数类型默认、**参数判定顺序依赖修复 + `KlrFunc.opaque` 标记**（2026-12-24，见下方已实施块）；golden `test_escape_noesc.kl` + `test_annotation_noesc{,_warn}.kl` + `test_escape_readonly.kl` + `test_escape_intrinsic_noesc{,_nocaller}.kl` + `test_escape_readonly_nocaller.kl` + `test_escape_stub_args.kl`，debug lit 759 + C 18/18。**剩余**：推断摘要跨模块导出（`print` 等 Koala 包装函数的分析结论不进 .klc，用户侧 `print(p)` 仍逃逸）；只读 opcode 健全性决策（用户 `fmt/hash/len` 方法可能保留 self，合约式 vs 按方法判定）；std 只读 native 标注；「堆/全局持有栈对象」运行时断言（随步骤 3）
- [ ] 步骤 4b：性能测试文件——`bench/alloc_escape.kl`（专测逃逸：短命 Point 仅传只读 native str/len，4a 前实测 1.00×、4a 后 Point 判 NONE→SROA 消分配预期大幅提速）+ `bench/alloc_list.kl`（容器吞吐参照，list 经存储型 append 逃逸 + 动态下标，实测 1.01× 噪声、4a 后仍 ≈0）+ `bench/alloc_sroa.kl`（SROA 探针：短命 Point 纯局部读写、不经 native，步骤 2 已实测 7.71×）；开/关 `--enable-escape` hyperfine 对比记录于详情
- [ ] 步骤 5：JIT 收益——`src/jit/emit.c` 对 NONE 对象省去分配调用与写屏障
- [ ] 步骤 6：全量验证——`./build-debug.sh` + `./test-debug.sh` + `./test-asan.sh` 通过；`bench/` 对比开/关 `--enable-escape` 的性能与 GC 压力

---

### 详细描述

<details>
<summary>🐞 现象</summary>

逃逸分析已实现但未产生任何收益：

- `include/parser/escape.h` + `src/parser/opt/escape.c` 已提供 `kl_escape_pass`，对 `OP_NEW`、`OP_BUILD_TUPLE` 分配点及函数参数给出 `KLR_ESC_NONE` / `KLR_ESC_GLOBAL` 判定，默认 GLOBAL（保守），`--enable-escape` 开启、`-g` 下跳过、`--dump=escape` 打印结果。
- 全仓检索 `kl_escape_pass`，除自身实现与头文件声明外**无任何调用者**：`src/parser/opt/opt.c`、`pass.c` 均未挂接该 pass，`insn->escape` / `param->escape` 的判定结果没有被任何后续优化消费。

即：分析是"只读"的死代码，NONE 对象仍照常堆分配、进 GC、带写屏障。

</details>

<details>
<summary>🔬 最小复现</summary>

```koala
class Point { var x int; var y int }
func dist() int {
    let p = Point()
    p.x = 3
    p.y = 4
    return p.x * p.x + p.y * p.y
}
func main() { print(dist()) }
```

`koalac min.kl --ssa --enable-escape --dump=escape`：`p` 应判 NONE，但生成的 IR / 运行时行为与不开逃逸分析完全一致——`OP_NEW` 仍在，对象仍堆分配。理想结果：`p` 被标量替换为两个寄存器，`OP_NEW` 消失。

</details>

<details>
<summary>🧩 根因</summary>

分析 pass 与优化消费端脱节：`kl_escape_pass` 只把结论写进 `KlrInsn.escape` / `KlrParam.escape`，没有 pass 注册到管线，也没有基于结论的变换（标量替换、栈分配、屏障消除）。

</details>

<details>
<summary>💥 影响</summary>

- 短生命周期对象（临时 Point、元组、迭代器状态等）全部走堆分配 + GC 回收，热点循环 GC 压力大。
- NONE 对象的字段写入仍触发写屏障，JIT 下额外开销。
- 已实现的分析代码零收益，属半成品功能。

</details>

---

### 修复方案

<details>
<summary>🛠️ 方案总览与取舍</summary>

| 方案 | 收益 | 风险 | 改动范围 |
|---|---|---|---|
| 标量替换（SROA） | 省掉分配与 GC 压力，字段进寄存器 | 低 | 仅 IR pass |
| 栈分配 | 省掉分配 | 高（GC / 协程） | GC、解释器、JIT |
| 消除写屏障 | 中 | 中 | 代码生成 |

优先级：先做步骤 0–2（接入 + 验证 + SROA），收益最大、不碰运行时；步骤 3 栈分配放最后，必须过 asan 回归；步骤 4、5 视步骤 2 收益再排期。

</details>

<details>
<summary>📋 步骤 0：接入 pass 流水线</summary>

- 在 `src/parser/opt/opt.c` / `pass.c` 的管线中注册 `kl_escape_pass`，位置：irgen/SSA 构造之后、DCE 之前；若与 inline 共存，放在 inline 之后（内联后视野更大，判定更准）。
- 确认命令行 `--enable-escape`、`--dump=escape` 已接线；`-g`（`debug_info_enabled()`）下 pass 直接返回的语义保持不变（调试器需要真实对象）。
- 验证：`koalac --ssa --enable-escape --dump=escape` 能打印判定；不开选项时 IR 与现状逐字节一致。

</details>

<details>
<summary>✅ 已实施（步骤 0，2026-12-24）</summary>

实施前发现 escape.c 比索引描述更「半成品」：文件未列入 CMake、`KlrInsn`/`KlrParam` 无 escape 字段、`escape_enabled()`/`dump_escape_enabled()`/命令行选项均不存在（该文件此前根本编译不过）。实际改动：

- `include/parser/ir.h`：`KlrParam`、`KlrInsn` 各加 `int escape` 字段
- `src/parser/klr/insn.c` `new_insn` / `src/parser/klr/ir.c` `klr_func_add_param`：创建时默认 `KLR_ESC_GLOBAL`（保守）
- `include/parser/cmd.h`：`enable_escape` + `DUMP_ESCAPE = 1 << 12` + `escape_enabled()` / `dump_escape_enabled()` 宏
- `src/parser/koalac.c`：`--enable-escape`（long opt 21）、`--dump=escape` 解析、usage 文案；管线在 `kl_ssa_opt` 之后（inline/opt/ssa 全部完成）、`kl_domtree`/isel 之前调用 `kl_escape_pass`（模块级只读分析，不进 per-func PassManager）
- `src/CMakeLists.txt`：列入 `parser/opt/escape.c`

验证（debug 构建）：

- `./build-debug.sh` 全量编译通过；`./test-debug.sh` lit 748 过（1 unsupported）+ C 18/18
- Point 局部读写例：`dist` 的 `p` → no-escape；`return` 例 `esc_ret` 的 `q` → escapes；`print` 的 build_tuple → escapes，判定符合预期
- `-g --enable-escape --dump=escape`：无输出（抑制生效）
- 不开 `--enable-escape`：行为与改动前一致（分析只读，字段默认 GLOBAL 无消费方）

插曲：验证用的单行 class 复现文件踩中既有 parser 崩溃（与本次改动无关，不开逃逸也崩），已另立 [gh-158](issue-gh-158.md) 跟踪。

</details>

<details>
<summary>✅ 已实施（步骤 1，2026-12-24）</summary>

工作区已有随 escape.c 一起准备的 `test/test-ir/test_escape.kl`（`--irgen --enable-escape --dump=escape` + FileCheck），步骤 0 接线后直接生效，覆盖：局部读写、return、存全局、存他人字段、跨函数参数传播（reads/passed/keep/keep_caller/give_back）、元组局部与入 print、list 存储、phi 合并后存全局、身份比较（`==`）保守逃逸、类自动生成方法参数判定。

本次新增 3 个场景（先实测 dump 再写 CHECK）：

- `phi_local`：phi 合并后只读字段 → 两个 alloc 均 no-escape
- `via_mutable_value`：可变函数值调用（callee 不可解析）→ 实参 escapes
- `via_value`：不可变函数值解析到 lambda（`resolve_func_value`）→ 实参 no-escape

已知限制（保守侧，后续步骤再补）：

- 闭包捕获局部变量：语言尚未实现（见 test_lambda_newline_semi.kl 注释），无法构造用例
- yield / 协程传递：需 std 协程库，未建模 op 走 default → GLOBAL，安全；用例暂缓
- golden 仅覆盖 `--irgen` 路径；`--ssa` 路径 SSA 编号不同，需独立 CHECK 前缀，暂不重复

验证：`lit test_escape.kl` PASS；`./test-debug.sh` 全量回归（见步骤 1 完成时的日志）。

</details>

<details>
<summary>✅ 已实施（步骤 2，2026-12-24）</summary>

新增 `src/parser/opt/sroa.c` + `include/parser/sroa.h`，`kl_sroa_pass(m)` 在 `kl_escape_pass` 之后调用（同受 `--enable-escape` 门控、`-g`/`--debug` 抑制）。管线位置不变（ssa_opt 之后、domtree/isel 之前），故作用于**退出 SSA 后的局部槽 IR**，而非 SSA 寄存器——这是与原计划措辞的唯一偏差，语义等价且更贴合现有 IR 形态。

替换条件（全部满足才动手，保守）：

- 分配点是 `OP_NEW` 且 `escape == KLR_ESC_NONE`，类为本模块 `KLR_VALUE_KLASS`；
- 新对象恰好 move 进**一个不可变局部槽**（`def_count == 1`），至多再作为唯一实参传给本类一个**平凡 `__init__`**（单基本块，体内仅「向 self 的常量标量字段存常量默认值 + ret void」，允许空体）；
- 该槽的所有使用都是 `OP_GET_FIELD` / `OP_SET_FIELD`，字段为常量 `KLR_VALUE_FIELD` 且类型属 int/float/bool。

变换：每个被访问字段建一个可变局部槽，在分配点用「构造器常量默认值（若有）否则零值」初始化；`set_field` 改 `move` 入槽，`get_field` 的结果用 `replace_all_uses_with` 替换为槽后删除；再删 move、平凡 ctor 调用、`OP_NEW`。未被访问的字段随对象一起消失（对象不逃逸、身份不被使用，安全）。

实现要点 / 踩坑：

- **`fini_use` 会自动删局部槽**（`insn.c:42–48`：某 local 的最后一个 def 被移除时自动 `klr_erase_insn`）。因此删掉对象槽的 move 后槽已被自动删除，**不能再显式删槽**，否则 double-free（首版即踩中，mm.c:134 magic 校验 FATAL，已修）。
- 先收集候选 alloc 再逐个变换：一次 rewrite 会删除散布在函数各块的指令，边遍历边删会悬空迭代器。
- 读前未写保持零值：零初始化 move 保留堆对象原本的零值语义；`test-run` 用例覆盖。

CLI：koalac 与 koala 驱动均补 `--enable-escape`（koala 经 `args.c` 选项 15 转发）、`--dump=sroa-ir`（`DUMP_SROA_IR = 1<<13`）及 usage。

验证：`test/test-ir/test_sroa.kl`（golden：dist 写读 / 默认值 / 零初始化 / return·带参 ctor·可变槽三类保持堆分配不 dump）+ `test/test-run/test_sroa.kl`（默认 / --ssa / --enable-escape / --ssa --enable-escape 四组合输出一致）均 PASS；`./test-debug.sh` lit 750 + C 18/18；ASAN 见步骤完成日志。

</details>

<details>
<summary>✅ 已实施（步骤 2b，2026-12-24）</summary>

**首版崩溃与根因**：2b 首版把常量元素直接替换进读取点后，`--ssa --enable-escape` 下 `tup_snapshot` 触发 `isel.c:395 ASSERT(insn->flags & KLR_INSN_FLAGS_INLINED)`——sroa 当时排在所有清理 pass 之后，替换产生的双常量二元（`mul 1, 100`）无人折叠，isel 断言这类指令只能来自内联器。类对象路径（常量默认值参与常量运算）同隐患。

**管线调整**（`koalac.c`）：escape+sroa 从 ssa_opt 之后移到 `kl_inline` 之后、`kl_optimize` 之前——判定能看到内联后的函数体，拆出的槽与常量交给后续 const-copy-prop / lvn / DCE / SSA 自然清理并进寄存器。兜底：sroa 改过的函数自跑 `klr_const_copy_prop_pass` + `klr_dce_pass`，覆盖不开优化的路径，保证不留双常量二元。已知限制：recursive-self-inline / unroll 后新增的分配点首版不做第二轮。

**元组三形态分工**：

- A. `OP_BUILD_TUPLE`（元素不全是常量）→ sroa：不逃逸、仅经一个不可变局部槽、只用常量在范围下标 `OP_SEQ_GET` 读、元素为标量；**每个被读元素统一在构造点建不可变快照槽 `%t.<i>`**（弃用首版 `stable_value` 判定——元组是构造时快照语义，`var x` 建元组后改写不影响元组内容；快照能否前递交给 const-copy-prop 判断，其「mutable local 不传播进 let」保护恰好保证安全）。变参形式（`num_args > 0`）与元组的任何 call 一律跳过。
- B. 全常量元组（irgen `emit_ir_tuple` 直接生成 `move %t, tuple(...)`，`klr_const_tuple` 常量池共享对象）→ 无分配指令、无逃逸判定，sroa 不碰；其常量下标读折叠（const-copy-prop `do_const_tuple_fold` + SCCP `OP_SEQ_GET`，含嵌套逐层折）属常量传播收益，已拆至 [gh-159](issue-gh-159.md) 跟踪。
- C. 变参 `build_tuple, nargs=N` → 跳过。

**测试**：

- 重做 `test/test-ir/test_sroa.kl` 基线：清理后 dump 为折叠终态（dist→ret 25、默认值→ret 7、零初始化→ret 0、快照→ret 1），新增 `sroa_default_mul`（常量默认值×常量→ret 700）钉住崩溃回归。
- `test/test-run/test_sroa.kl` 保留 `tup_snapshot`（111）与 `default_mul`（700）作崩溃回归，四组合输出一致；常量元组折叠的 golden 与运行用例（`test_const_tuple_fold.kl`、`const_tup_nested`、`test_tuple_2.kl` 基线更新）见 [gh-159](issue-gh-159.md)。

**验证环境插曲**：koala 驱动经 `posix_spawnp("koalac")` 按 PATH 找编译器，env.sh 不改 PATH，直接跑 `build/debug/bin/koala` 会调到安装版旧 koalac；lit 会把 `build/debug/bin` 置顶 PATH，以 lit 结果为准。

验证：`./test-debug.sh` lit 751 过（752 发现，1 unsupported）+ C 18/18；`./test-asan.sh` lit 751 过（1 unsupported）+ C 17/17，无 sanitizer 报错。

</details>

<details>
<summary>📋 步骤 1：正确性验证（先于任何变换）</summary>

用 `--dump=escape` 对照下列场景逐一核对，全部符合预期才进入步骤 2：

- 只在局部读写字段 → NONE
- 被 `return` → GLOBAL
- 存进全局变量或其他对象的字段 → GLOBAL
- 被闭包捕获 → GLOBAL
- 传给函数体不可见的被调函数 → GLOBAL
- 传给参数判定为 NONE 的可见函数 → NONE（跨函数传播）
- `yield` / 协程间传递 / 反射 / `id()` 等需要对象身份的操作 → GLOBAL
- phi / select / 不逃逸元组包裹 → 随成分传播

测试：在 `test/test-ir/` 新增 `.kl` 用例 + FileCheck 校验 dump 输出（golden），覆盖以上每类场景。

</details>

<details>
<summary>📋 步骤 2：标量替换（SROA，优先实施）</summary>

新建 `src/parser/opt/sroa.c`，在 escape pass 之后运行，随后再跑一遍 DCE：

- 适用条件：对象判定 NONE；类型字段布局固定（类实例、元组）；对象未被"整体使用"（未作为整体 move 进 phi、未被动态下标访问字段、未传给任何调用）。
- 变换：为每个字段建一个 SSA 寄存器；`GET_FIELD` / `SET_FIELD` 改写为 move；删除 `OP_NEW` / `OP_BUILD_TUPLE`。
- 首期不处理：对象经 phi 合并、动态字段访问、字段数不定（先保守跳过，留待后续）。
- 只改 IR，不涉及 GC 与运行时，风险最低。
- 测试：`test/test-ir/test_sroa.kl`（IR 层校验 OP_NEW 消失、字段变寄存器）+ `test/test-run/`（运行结果正确性），含循环内分配、条件分支写字段等场景。

</details>

<details>
<summary>📋 步骤 3：栈上分配（可选，需 GC 配合）</summary>

对无法标量替换但判定 NONE 的对象做帧内分配：

- IR：新增 `OP_NEW_STACK`（或给 `OP_NEW` 加标志位），解释器与 JIT 都要支持在帧内布局对象。
- GC 约束：
  - 栈对象不得进入堆分配链表；
  - 标记阶段识别栈对象：跳过回收，但仍扫描其字段（字段可能指向堆对象）；
  - CMS 并发标记下写屏障对栈对象宿主的行为需逐一确认；
  - 协程栈切换 / 栈拷贝会使指向栈对象的指针失效：**含协程挂起点（yield / 可挂起调用）的函数一律不做栈分配**。
- 测试：`test/test-c/` 增加 GC 与栈对象交互的 C 用例；全量 `./test-asan.sh` 必过。
- 此步风险最大，放在 SROA 收益验证之后再启动。

</details>

<details>
<summary>📋 步骤 4：跨函数细化</summary>

- 利用已有的 `KlrParam.escape`：调用点实参若对应的被调函数参数为 NONE，实参对象保持 NONE（escape.c 的 propagate 已具备参数传播，需验证调用点消费）。
- 与 inline pass 配合：先内联再分析效果最好，确认管线顺序；对未内联的可见函数依赖参数结论。
- 测试：跨函数传参场景的 dump golden + 运行用例。

</details>

<details>
<summary>📋 步骤 4a：native 逃逸摘要</summary>

现状：`escape.c` `resolve_callee`（199–211 行）对无 Koala 函数体的 `@native`/`@intrinsic` 返回 NULL，所有实参判 GLOBAL（219–220 行）；函数值 / intf / 跨模块调用同理（300–301 行）。保守正确，但 `len(p)`、`print(p)`、`str(p)` 这类只读调用会让对象全判逃逸，SROA / 栈分配收益大减。

方案：给 native 加逃逸摘要，默认仍保守（无摘要一律 GLOBAL）。

- 摘要来源（**方案 A，已实现 2026-12-24**）：Koala 声明上加注解 `@native @noesc(a, b) func xxx(a, b)`。注解名定为 `@noesc`（裸 id 列表，复用 `annot_param` 加 `ANNOT_PARAM_ID`）；`combine_two_annotations` 扩展允许 `@native`/`@intrinsic`+`@noesc`，noesc 路由到 `PrefixFlags.noesc` 专用槽。`check_noesc_annotation` 校验：id 必须是入参名（否则 error）、标量入参（int/uint/float/bfloat16/bool/enum）报 warning 且不标记、单独 `@noesc`（无 `@native`/`@intrinsic`）报错。
- 实现链路：`FuncSymbol.noesc_params`（名字表）→ irgen `_declare_func`/`_add_method` 设 `KlrParam.noescape`；导入 native 走 `KlrExtFunc`，irgen `get_callable`/`emit_ir_ident` 设 `KlrExtFunc.noesc_mask`（按参数位图）。跨模块经 .klc **注解通道**往返（`write_meta_func` 写 `noesc` 注解、`load_func` 读回 `noesc_params`，`which=ANNOT_PARAM_ID` 只写 key 无 value，**不改二进制格式**）。escape.c `call_arg_is_noesc` 对 native/外部调用的 noesc 实参不升 GLOBAL。
- 语义：`@noesc(x)` = native 执行期间只读写 x 的字段，不把 x 存入全局 / 其他对象 / C 结构 / 回调 / 其他协程，不返回 x。返回参数本身或别名（identity、链式 append 返 self）的不得标。
- 首批范围（**待标注**）：仅只读核心 native；`append/insert/map[k]=v` 等存储型不标。`str` 是 Koala 函数（调 `to_str` intf）非 native，不能标 `@noesc`。
- 只读 opcode 建模（**已实现 2026-12-24**）：escape.c `classify_oper` 对 `OP_LEN/OP_HASH/OP_PRINT` 的实参不升 GLOBAL（只读）。注意 `print(p)`/`l.len()` 常下降为跨模块 std wrapper 的 `OP_IR_CALL`（opaque，实参仍保守逃逸）或经 `make_intf` 接口装箱逃逸；裸 `len(x)/hash(x)/print_intern` 才发射只读 opcode。golden `test_escape_readonly.kl`（hash 本地 tuple no-escape vs print 装箱逃逸）。
- 入参逃逸默认按类型（**已实现 2026-12-24，同日修订**）：`klr_func_add_param` 默认 `klr_type_may_ref(ts) ? GLOBAL : NONE`（标量入参恒 NONE）；`record_func` 按函数判定——非 opaque 函数入参一律取传播 verdict（无节点 = 只读 = NONE，与 caller 存在与否无关），opaque（`KlrFunc.opaque` 标记，`@native`/`@intrinsic`）入参绝不读 body：`@noesc` NONE、其余类型默认；`dump_func` 改打印 `param->escape`。合成 `__eq__/__ne__/hash/fmt` 按 `@native` 空体生成、带 opaque 标记，其引用入参判 escapes（`test_escape.kl` golden 已更新）。
- 与两个消费端的关系：
  - **SROA**：对象拆散后无法整体传 native，故对象整体传入任何调用（含 noescape native）一律不做 SROA；调用前物化重建对象留作后续优化，首期不做。native 摘要不影响首期 SROA 收益。
  - **栈分配**：摘要真正的用武之地。额外硬性条件：native 不得中途挂起协程（可能挂起 → 视为逃逸，防栈拷贝后指针失效）；native 内触发 GC 时栈对象须可作根被扫描（复用 shadow stack）。
- 内置类型方法同为 native，按同一注解机制标注（`contains/index/==` 只读可标，`append/insert` 存储不标）。
- 防注解错误（写错 = 内存 bug）：debug/asan 构建加运行时断言——栈对象带标志位，写屏障 / 全局赋值发现「堆对象字段或全局指向栈对象」即 ASSERT；`./test-asan.sh` + `./build-std-koala-examples.sh` 覆盖全部已标注函数。
- 测试：`test/test-ir/` dump golden（noescape 参数实参判 NONE、未标注判 GLOBAL、返回参数别名判 GLOBAL）+ `test/test-run/` 运行用例 + asan。

</details>

<details>
<summary>✅ 已实施（4a 细化：@intrinsic 支持 + 顺序依赖修复 + opaque 标记，2026-12-24）</summary>

**@noesc 配 @intrinsic**：`combine_two_annotations` 允许 `@native`/`@intrinsic` + `@noesc`（任意顺序，须分行），`@noesc` 仍路由专用槽；错误文案同步。动机：`print_intern` 是 `@intrinsic`，标注后 Koala 包装 `print` 可自动继承。golden `test_escape_intrinsic_noesc.kl`。

**顺序依赖缺陷（已修）**：包装函数调用同模块 `@noesc` intrinsic，其参数 verdict 随「是否存在下游 caller」翻转（无 caller → escapes，有 caller → no-escape），两种情况 IR 完全相同。根因：`record_func` 用「参数在传播图有无节点」代表「体是否被分析」——参数体内只读时永不建节点，无 caller 加边就被误回落到类型默认 GLOBAL。修复：**按函数判定**——非 opaque 函数一律取 `verdict()`（无节点 = NONE）；复现 golden `test_escape_intrinsic_noesc_nocaller.kl` 转 PASS。这也是 std 内 `print` 的 `objs/sep/end` 全判 escapes 的根因。

**opaque 标记驱动（用户规则：native/intrinsic 参数判定绝不读 body）**：`KlrFunc` 新增 `int opaque`，irgen 对 `@native`/`@intrinsic`（含带 fallback 体的 native、合成 `__eq__/__ne__/hash/fmt` 桩——按 `@native` 空体生成）设置，specialize clone 继承。escape.c `resolve_callee`/`record_func` 只看标记，不扫函数体形态；`@noline` 与空体 Koala 函数不再被误当 opaque（体可见、可分析）。新增 golden `test_escape_readonly_nocaller.kl`（只读参数无 caller 判 NONE、空体函数可分析）、`test_escape_stub_args.kl`（对象传合成 `__eq__` 桩判 escapes）。

验证：`./build-debug.sh` 无警告；`./test-debug.sh` lit 759 过（760 发现，1 unsupported）+ C 18/18；`./test-asan.sh` lit 759 过（1 unsupported）+ C 17/17，0 sanitizer 报错。规则文档 [koala_escape_rules.md](../docs/koala_escape_rules.md) §1.2/§1.3 已同步。

</details>

<details>
<summary>📋 步骤 4b：性能测试文件（度量逃逸收益）</summary>

持续记录见 [docs/koala_escape_perf.md](../docs/koala_escape_perf.md)。三个基准角色不同（2026-12-24 实测，hyperfine 预热 3 + 测 10，JIT 生效）：

- **`bench/alloc_escape.kl`（专测逃逸分析，主基准）**：每轮新建短命 Point、写两字段、仅传只读 native `str`→`len` 后丢弃，语义上不逃逸（Point 实现 `ToString`，`to_str` 返回常量串）。
  - 现状（4a 未做）：`str(p)`/`len` 被 escape.c 判 GLOBAL → Point escapes，开/关 escape **227.2 vs 227.4 ms = 1.00 ± 0.02×**（零差异）。
  - 4a 落地后：只读 native 标 `@noescape` → Point 保持 NONE → SROA 拆成寄存器、删每轮分配 → 预期大幅提速。参照：纯局部读写的临时 Point 循环（无 native），SROA 已实测 **7.52×**（102→13.6 ms）。
- **`bench/alloc_list.kl`（容器吞吐参照，非逃逸敏感）**：单个 list append 2M int 标量（内联存储、无逐元素堆分配）+ 动态下标求和。list 经**存储型** native `append` 逃逸、且动态下标 2M 元素本就不能 SROA/栈分配 → 开/关 escape **108.8 vs 107.6 ms = 1.01 ± 0.04×**（噪声），**4a 后仍 ≈0**。用作对照：逃逸分析不改善容器扩容/标量存储吞吐。
- **`bench/alloc_sroa.kl`（SROA 标量替换探针）**：短命 Point 纯局部读写、**不经任何 native**，Point 判 NONE → SROA（步骤 2，已实现）拆寄存器、删每轮分配 → **103.7 vs 13.5 ms = 7.71 ± 0.84×**。证明纯局部读写无需 4a 即获益；与 `alloc_escape` 的差距即只读 native 闸门代价（4a 要消除的部分）。

跑法：`koala bench/<file>.kl` vs `koala bench/<file>.kl ++ --enable-escape`。koala 经 PATH 找 koalac，须 `PATH=build/debug/bin:$PATH` + `LD_LIBRARY_PATH=build/debug/lib:test/test_pkg` + `KOALA_PATH=libs/std/dist/:libs/koala/dist/:test/:./`，否则调到安装版旧编译器。

</details>

<details>
<summary>📋 步骤 5：JIT 写屏障与分配消除</summary>

- `src/jit/emit.c`：对 NONE 对象的字段写入省去写屏障（对象不在老年代堆中，无需 card marking / SATB）；配合步骤 3 省去分配调用。
- 前提：步骤 3 的 GC 语义确认完毕，否则只做 SROA 带来的自然消除，不单独动屏障。
- 测试：JIT 路径回归 + asan。

</details>

<details>
<summary>✅ 验证计划（每步通用）</summary>

- 每个小步骤完成后：`./build-debug.sh` → `./test-debug.sh` → `./test-asan.sh`，全过再进入下一步。
- 性能：`bench/` 对比开 / 关 `--enable-escape` 的耗时与 GC 分配计数，记录到本详情页。
- `-g` 构建行为不变（逃逸优化全部关闭），调试用例回归。

</details>