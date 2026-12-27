# Koala SSA 优化管线：现状与规划

> 本文档记录 `--ssa` 优化管线（`kl_ssa_pipeline`）的当前实现现状，以及后续可以支持的方向。
> 规划部分仅为记录与讨论依据，**尚未开始实现**；具体开工时再按 `issues/` 规范建 GitHub issue 跟踪。
>
> 整理日期：2026-12-25

---

## 1. 总览

SSA 管线是**可选路径**：只有加 `koalac --ssa`（驱动入口为 `koala -O`）才启用，默认 VM 路径不经过它。
入口在 `src/klr/opt/opt.c` 的 `kl_ssa_pipeline()`，由 `src/parser/koalac.c` 在
`ssa_enabled()` 时调用，位于 inline 之后、domtree dump / isel 之前；与传统管线
`kl_opt_pipeline()`（opt 轮 + rsi + 传统 unroll）互斥，二者只会运行其一。

```mermaid
flowchart LR
A[normalize + CFG 清理 + DCE] --> B[kl_do_ssa<br/>Braun 算法构建 SSA]
B --> C[SCCP ⇄ GVN 不动点<br/>最多 4 轮 + 编译期诊断]
C --> D[kl_do_licm]
D --> E[unroll_ssa<br/>小循环剥离 + 再跑 SCCP/GVN]
E --> F[kl_exit_ssa<br/>phi coalescing + ssa_copy_prop + DCE]
F --> G[再跑一次非 SSA 清理管线]
```

每个阶段之后都有 `kl_verify` 校验 IR 合法性。

预处理与收尾复用**同一个 pass manager**（`ssa_opt_pass`：normalize + CFG 清理 +
DCE，gh-160 二期回退一期 pre/post 拆分）。编译期诊断与常量折叠全部并入 SCCP
（`sccp_fold.c`，仅供 SCCP）：`-O2` 在 SSA 内由 SCCP 报错（除零、常量 cast 溢出、
二元溢出、移位越界等）并折叠（str 比较、`range(10).end`、比较取反、不可变全局
传播），与 `-O1` 的 `const_copy_prop` 以双 RUN 对照测试锁一致性。每轮
`sccp_gvn_fixpoint` 之后若 `m->errors > 0` 立即短路返回（含 unroll 后的再折叠轮）。
`const_copy_prop` 不再挂在 SSA 管线，仅服务传统管线（`kl_opt_pipeline`）。

目录与库（2026-12-26 拆分）：KLR IR 与全部优化 pass 从 `src/parser/` 迁到
`src/klr/`（头文件对应 `include/klr/`），编成独立的 `libklir.so`；
`src/klr/opt/` 放传统 `-O1` pass 和两条管线共用的入口 / pass 框架，
`src/klr/ssa/` 放仅 `-O2` 使用的 SSA pass（含 SSA 构建 / 销毁 `ssa.c`）。
parser（前端 + 后端）仍编进 `libparser.a` 并链接 `libklir.so`；klir 对
typespec / symbol / irgen 的引用由宿主可执行文件（koalac）在链接期提供。
IR 层不再包含 `cgen.h`：后端私有状态由驱动（`koalac.c`）在
`klr_destroy_module` 之前显式调用 `kl_fini_codegen` 释放，谁跑 codegen 谁收尾。

---

## 2. 已支持的组件

### 2.1 SSA 构建 / 销毁（`src/klr/ssa/ssa.c`）

- **构建算法**：Braun 等人的按需构建法（"Simple and Efficient Construction of
  SSA Form"），不预先计算支配边界：
  - `write_variable` / `read_variable`：按基本块维护 `current_defs` 映射；
  - `read_variable_recursive`：沿前驱回溯，前驱汇合处放置 incomplete phi；
  - `add_phi_operands`：块封口（sealed）后回填 phi 操作数；
  - `try_remove_trivial_phi`：全局级联删除平凡 phi（所有操作数相同或自引用）。
- `OP_MOVE` 只更新变量映射并前传源值，指令本身**未删除**
  （`klr_erase_insn` 被注释掉），靠后续 DCE 清理。
- 对模块级函数和 klass 方法分别执行，每个函数构建后跟一遍 `klr_dce_pass`。
- **销毁（`kl_exit_ssa`）**：`klr_phi_coalescing_exit_ssa_pass` +
  `klr_ssa_copy_prop_pass` + `klr_dce_pass` + `klr_normalize_pass`。

### 2.2 SCCP（`src/klr/ssa/sccp.c`）

- 稀疏条件常量传播，三层格：TOP / CONST / BOTTOM，单调下降 meet。
- 双工作表驱动：CFG 边可达性 + SSA 值格下降。
- 能折叠常量、判定不可达块并配合 CFG 清理删除死分支。
- **编译期诊断**（gh-160 二期，`klr_sccp_diagnose`）：分析不动点后、重写前跑一遍，
  只查可达块、只认最终 CONST 格值；除零、int/uint/float/bf16 常量 cast 溢出与精度
  损失、移位负数/越界、add/sub/mul/div/mod 常量溢出（Go 规则，含 `INT64_MIN/-1`）、
  nil 强解包警告。带 `KLR_INSN_FLAGS_INLINED` 的指令（共用 inline 内联体与 SSA
  unroll 副本）豁免报错、留给运行时。
- **折叠规则**（`src/klr/ssa/sccp_fold.c`，仅供 SCCP）：算术/比较/一元（溢出报错
  不折）、str/bool/nil 比较、类符号 EQ/NE、完整常量 cast（int↔float、any 装箱、
  同类型解包）、`range(...).start/end/step`、常量 tuple 下标、不可变全局记录/传播；
  重写阶段加逻辑 peephole（双重 lnot、`!(a<b)`→`a>=b`（float 除外）、LAND/LOR 短路）。

### 2.3 GVN（`src/klr/ssa/gvn.c`，约 429 行）

- 适配层：把 `KlrFunc` 映射到 IR 无关的 `common/gvn.h`（乐观 RPO 算法，
  `gvn_rpo.c`），消除被支配的等价表达式。
- 常量 / 参数 / 符号作为 `sbb` 头的伪指令参与编号；常量折叠不走库内
  int64 语义（避免无符号比较、窄整数、溢出折错），由 Koala 自己的
  `sccp_fold.c` 保证语义。
- call、load、方法调用等按 OPAQUE 处理，不参与值编号。

### 2.4 SCCP ⇄ GVN 不动点（`opt.c: sccp_gvn_fixpoint`）

- 最多 4 轮：SCCP 折叠常量、删块给 GVN 制造等价表达式；GVN 合并又给
  SCCP 带来新常量 / phi。每轮后跟 CFG 清理和 DCE；某轮无变化即收敛退出。

### 2.5 LICM（`src/klr/ssa/licm.c`，约 388 行）

- 基于 `looptree.h` 的自然循环识别（header H、唯一被 H 支配的 latch L、
  唯一循环外前驱 preheader P）。
- 循环不变量外提到 preheader（P 支配 H，H 支配整个循环体）。

### 2.6 SSA 循环展开（`src/klr/ssa/unroll_ssa.c`，约 776 行）

- 第一版只做**常量 trip count 的全展开（peel）**，部分展开（partial unroll）
  明确推迟。约束：
  - `UNROLL_MAX_TRIPS = 16`、`UNROLL_MAX_INSNS = 256`、`UNROLL_MAX_PER_FUNC = 8`；
  - 最内层循环、单 latch、单 preheader、单入口；
  - 计数器是 H 中的 phi，常量 int 初值，步进为 `add|sub C, K`；
  - 出口测试为常量 limit 的比较，trip count K 满足上述上限；
  - 循环值的外部使用必须是出口块已有 phi 的操作数，或可插入新 phi。
- 剥离 K 份拷贝放在 H 之前，原循环保留；拷贝不给常量计数器，靠随后的
  SCCP/GVN 不动点把计数器折成常量并删掉不可达的原循环。
- 与传统（非 SSA）`unroll.c` 互斥：`--ssa` 下展开在 `kl_ssa_pipeline` 内部进行；
  无 `--ssa` 时 `--unroll` 只需 `--opt`，在 `kl_opt_pipeline` 内进行（`opt.c`），
  支配树由 unroll 自建自销。

### 2.7 退出 SSA：phi coalescing（`src/klr/ssa/phi_coalescing.c`，约 1189 行）

- 同余类（congruence class）合并 phi 与其操作数的活跃区间，减少 de-SSA
  引入的 move。
- 干涉判断基于 **CFG（支配 + 活跃性）**，而非线性区间（gh-161）：对两个
  SSA 值，取定义点支配另一方者，若其一在另一方的定义点仍活跃则干涉
  （Boissinot 方法）；定义点互不支配则必不干涉。常量以其各 copy 落点
  （前驱出口）为定义点。`_values_interfere()` 复用 `_value_live_in()` 沿
  CFG 回溯活跃性，支配关系用 `klr/domtree.c`（`klr_dominates`）。旧的
  `_assign_coord`/`_build_interval*`/`_intervals_overlap` 线性模型已删除。
- 不动点合并前若两值已属同一同余类则直接跳过（`_try_merge` 的
  `cls_dst == cls_src` 守卫）：调用方持有的 repr 在前一次合并（含 leader
  交换）后可能过期，放行会导致 `_union_class(A, A)` 自合并清空成员表、
  使不动点死循环。
- phi 转成各入边上的拷贝；**并行拷贝**语义正确处理交换环
  （`a, b = b, a`：先读后写）；**临界边**（critical edge）按需拆分，
  保证拷贝只在自己的边上执行。
- 之后 `ssa_copy_prop` 前传 let 拷贝、DCE 连带删除 local、normalize 收尾。

### 2.8 非 SSA 配套 pass（`kl_ssa_pipeline` 首尾复用）

| pass | 文件 | 作用 |
|---|---|---|
| normalize | `klr/opt/normalize.c` | IR 规范化 |
| const_copy_prop | `klr/opt/const_copy_prop.c` | 非 SSA 常量 / 拷贝传播 + 编译期诊断；仅传统管线（`kl_opt_pipeline`），SSA 管线不挂（gh-160 二期脱钩） |
| lvn | `klr/opt/lvn.c` | 局部值编号 |
| cfg_bb_opt | `klr/opt/cfg_bb_opt.c` | 删纯跳转块 / 分支折叠 / 删无用块 / 合并块 |
| dce | `klr/opt/dce.c` | 死代码消除 |
| ssa_copy_prop | `klr/ssa/ssa_copy_prop.c` | de-SSA 后前传 let 拷贝（不折叠），仅 SSA 管线 |
| inline | `klr/opt/inline.c` + `inline_cost.c` | 内联（在 SSA 之前运行） |

### 2.9 支撑设施

- `klr/domtree.c`（支配树 / RPO）、`klr/looptree.c`（自然循环）、
  `klr/verify.c`（每阶段 IR 校验）、`klr/printer.c`（IR dump）。

---

## 3. 开关与调试

| 开关 | 说明 |
|---|---|
| `koala -O` | 驱动传 `--ssa` 给 `koalac`，启用 `kl_ssa_pipeline`；`--debug` 下被忽略、退回传统 opt（`--opt`）并输出 warning |
| `koalac --ssa` | 编译器侧开关：启用 SSA 流水线，并关闭传统 opt；与 `--opt`、`-g` 同时指定会报错退出 |
| `--unroll` | 循环展开；`--ssa` 下走 `unroll_ssa`，否则只需 `--opt` 走传统 `unroll.c` |
| `--dump=domtree` | 只打印支配树，不触发建树；每次 `klr_func_build_domtree` 建树（unroll / licm / unroll_ssa）时即打印，带 `(Iter N)` 迭代号（`fn->domtree_times`，末次即最终树） |
| `--dump=ssa` | `DUMP_SSA_IR`：dump SSA 构建后、unroll 后、de-SSA 后的 IR |
| `--dump=ir` | `DUMP_IR`：pass manager 各 pass 后的 IR |
| `--dump=unroll-ir` | `DUMP_UNROLL_IR`：传统 unroll 的 dump |

## 4. 现有测试

- `test/test-run/`：`test_ssa_loop_if.kl`、`test_ssa_parallel_copy.kl`、
  `test_func_value_ssa_merge.kl`、`test_sccp.kl`、`test_gvn.kl`、
  `test_licm.kl`、`test_unroll.kl`、`test_unroll_partial.kl`、
  `test_range_direct_field.kl`（gh-162：常量 range 直接字段访问，默认 / `-O` 双 RUN）
- `test/test-ir/`：`test_ssa.kl`、`test_ssa_parallel_copy.kl`、
  `test_unroll_ssa.kl`、`test_sccp.kl`、`test_licm.kl`、`test_unroll.kl`、
  `test_ssa_fold_parity.kl`（gh-160：`--opt`/`--ssa` 最终 IR 折叠对照，二期由 SCCP 折叠）
- `test/test-kl/`：除零 / 常量 cast 溢出 / 移位越界等报错测试均为
  `--opt`/`--ssa` 双 RUN，两侧诊断一致（gh-160 二期：`-O2` 由 SCCP 报错）

---

## 5. 已知问题

- **死分支常量错误的 `-O1`/`-O2` 诊断差异**（gh-160 二期，设计如此）：`-O1` 的
  `const_copy_prop` 遍历所有块（含随后被 CFG 清理删掉的死块），`-O2` 的 SCCP 只
  诊断可达代码——`if false { var x = 1 / 0 }` 在 `-O1` 报除零、`-O2` 不报。
- issue-94（常量空区间导致累加器被合并）与 gh-161（线性区间不感知 CFG）
  均已修复，见 `issues/done/issue-94.md`、`issues/done/issue-gh-161.md`。

---

## 6. 可以支持的方向（规划，未开工）

按收益 / 难度排序：

| # | 方向 | 说明 | 难度 |
|---|---|---|---|
| 1 | ~~修 issue-94~~（已完成） | phi coalescing 改为基于 CFG 支配关系 + 活跃性判干涉（gh-161） | — |
| 2 | **SSA 内 copy propagation / 冗余 phi 删除** | 现在只在 exit 后跑 `ssa_copy_prop`；构建时 `OP_MOVE` 未删（`klr_erase_insn` 被注释），可在 SSA 形态下统一前传并清理 | 低 |
| 3 | **尾递归转循环** | SSA 上把自尾调用改写为循环 + phi，实现自然 | 低 |
| 4 | **ADCE（激进死代码消除）** | 基于控制依赖（后支配树）删除无用分支，强于现有 mark-sweep 式 `dce.c` | 中 |
| 5 | **归纳变量优化 + 强度削减** | 利用 `looptree.c` 识别基本归纳变量（BIV），派生归纳变量（`i*k+b`）改累加或消除；乘法降加法 | 中 |
| 6 | **范围分析 / 边界检查消除** | 在 SCCP 格上扩展区间格，消除数组越界检查、配合 `--int-trap` 的溢出检查；VM 与 JIT 都受益 | 中高 |
| 7 | **SSA 形态下的 inline** | `inline.c` 目前在 SSA 之前跑；SSA 内内联后立刻再跑 SCCP/GVN 折叠一轮，跨函数常量传播效果更好 | 中 |
| 8 | **GVN-PRE / 部分冗余消除** | 现有 GVN 只消全冗余（被支配的等价式）；基于支配树的 PRE 可处理部分冗余，与 LICM 互补 | 高 |
| 9 | **类型特化 / 去装箱** | 用 SSA def-use 链推断单态类型，配合 `klr/specialize.c` 与 JIT；可推进 issue-92（`var` / 形参仍为 call） | 高 |
| 10 | **逃逸分析 + 标量替换（SROA）** | 不逃逸对象拆成 SSA 标量，省堆分配与 GC 压力 | 高 |
| 11 | **内存 SSA / store→load 转发** | 字段与全局读写目前不在 SSA 内（GVN 视 load 为 OPAQUE）；引入 MemorySSA 后可做冗余 load 消除 | 高 |
| 12 | **退出 SSA 质量提升** | coalescing 引入干涉图 + 边权重（按执行频率），减少热路径上的 move | 中 |
| 13 | **partial unroll / 运行时 trip count 展开** | `unroll_ssa.c` 明确推迟的部分展开；非常量 trip count 的循环按比例展开 | 中 |

### 建议推进顺序

1. issue-94 / gh-161 已修复，「双循环累加器」与 CFG 干涉回归测试已补
   （`test_phi_const_coalesce.kl`、`test_phi_cfg_interference.kl`）；
   下一步评估把 `-O2`（SSA）设为默认。
2. 做 #2（copy prop）与 #3（尾递归），改动小、见效快。
3. 做 #5（归纳变量）与 #6（范围分析），对循环性能收益最大。
4. #7–#11 属中长期，开工时各自建 GitHub issue（`issues/issue-gh-<N>.md`）跟踪。

---

## 7. 相关源码索引

| 模块 | 路径 |
|---|---|
| SSA 构建 / 销毁 | `src/klr/ssa/ssa.c` |
| 管线入口 | `src/klr/opt/opt.c`（`kl_opt_pipeline` / `kl_ssa_pipeline` / `sccp_gvn_fixpoint`） |
| SCCP | `src/klr/ssa/sccp.c` |
| GVN | `src/klr/ssa/gvn.c`（+ `src/common/gvn*`） |
| LICM | `src/klr/ssa/licm.c` |
| SSA 展开 | `src/klr/ssa/unroll_ssa.c` |
| phi coalescing | `src/klr/ssa/phi_coalescing.c` |
| 支配树 / 循环树 / 校验 | `src/klr/domtree.c`、`looptree.c`、`verify.c` |
| 开关定义 | `include/parser/cmd.h`、`include/args.h` |
| 管线调用点 | `src/parser/koalac.c` |
