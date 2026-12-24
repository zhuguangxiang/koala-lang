# gh-159. 常量元组折叠：const-copy-prop 与 SCCP 双路径折叠常量下标读（含嵌套）

← 返回 [问题索引](../issues.summary.md)

- [x] 非 SSA 路径：`const_copy_prop.c` 新增 `do_const_tuple_fold`（嵌套逐层折，pass 内循环到不动点）
- [x] SSA 路径：`sccp.c` `eval_insn` 新增 `OP_SEQ_GET` 分支（`--ssa` 关闭 `kl_optimize`，SCCP 是该路径唯一折叠机会）
- [x] 嵌套形态核实：三层嵌套 / 中间 let 变量 / 外常量内动态，两路径一致
- [x] 下标 guard 只认 `CONST_INT` 的依据：元组下标经类型检查限定为有符号 int（parser.c:46）
- [x] `const_copy_prop.c` 过时注释修正（tuple/range 实际可传播）
- [x] `test_const_tuple_fold.kl` 三形态 golden（no-opt / opt / ssa）+ 嵌套强化用例
- [x] 全量回归 `./test-debug.sh` + `./test-asan.sh`（debug lit 751 过/1 unsupported + C 18/18；asan lit 751 过/1 unsupported + C 17/17，无 sanitizer 报错）
- [x] gh-157 折叠部分迁出（保留 SROA），GitHub 159/157 已同步
- [x] 折叠核心收敛到 fold.c（`klr_fold_seq_get` / `klr_fold_range_field`），SCCP 与 const-copy-prop 共用消重（2026-12-24 行为等价重构，debug 全量 751+C 18/18 复绿）

---

### 详细描述

<details>
<summary>🐞 现象</summary>

全常量元组（元素全为不可变常量）的常量下标读 `t[i]`，在两条优化路径下都保留为运行时 `seq.get`，未折成元素常量：

- 非 SSA（`--opt`）：const-copy-prop 不处理 `OP_SEQ_GET`，读保留。
- SSA（`--ssa`）：`--ssa` 显式关闭 `kl_optimize`（koalac.c case 14 `enable_opt = 0`），const-copy-prop 根本不运行；SCCP `eval_insn` 对 `OP_SEQ_GET` 落到「everything else: conservative BOTTOM」，也不折。

实测 `koalac ct.kl --ssa --cgen --dump=code`：`return t[0]+t[2]` 仍是 `loadk tuple + seq.get_imm`，连 `if t[1]` 分支都保留。

</details>

<details>
<summary>🔬 最小复现</summary>

```koala
func f() int {
    let t = (1, 2, 3)
    return t[0] + t[2]
}
```

- `--opt`：期望 `ret 4`，实际保留 `seq.get`（修复前）。
- `--ssa`：期望 `ret 4`，实际 `loadk + seq.get_imm`（修复前）。

修复后两路径均折成 `ret 4 int64`。

</details>

<details>
<summary>🧩 根因</summary>

两个折叠器都缺 `seq.get <常量元组>, <常量下标>` 的处理：const-copy-prop 无对应 fold 函数；SCCP `eval_insn` 未覆盖 `OP_SEQ_GET`。而 `--ssa` 关闭 `kl_optimize` 使 const-copy-prop 缺席，SCCP 成为 SSA 路径唯一折叠机会，缺口在该路径完全暴露。

</details>

<details>
<summary>🧩 安全性与下标 guard 依据</summary>

**整体传播 / 元素折叠为何安全**：常量元组由 irgen `emit_ir_tuple` 经 `klr_const_tuple` 生成，`is_immutable_const`（irgen.c:2358）保证元素深度不可变（none/int/uint/flt/bflt16/bool/str + 元素全不可变的嵌套 tuple/range/slice）。可变对象（list/dict/set/类实例/bytes）不是常量，含它们的元组走 `OP_BUILD_TUPLE`（每次求值新建），永不进常量池。常量池对象跨多次求值共享，深度不可变是共享安全的前提（`test_const_mutable_fresh.kl` 钉住「每次求值新对象」语义）。全仓 `klr_const_tuple` 仅 irgen 一处调用（有 guard）；将来任何 pass 构造 `CONST_TUPLE` 须维护同一不变量。

**下标 guard 只认 `CONST_INT` 是完备的**：常量全集 11 种（ir.h:123–133：NONE/INT/UINT/FLT/BFLT16/BOOL/STR/BYTES/TUPLE/RANGE/SLICE）。但元组下标在类型检查阶段被限定为有符号 int（parser.c:46 `type_is_int`）——实测 `let i uint = 1; t[i]` 报错 `index of tuple must be int, but got 'J'`。所有有符号宽度（i8/i16/i32/i64）都是 `CONST_INT`；无符号 `CONST_UINT` 及其余 9 种作下标均被类型检查拒绝。故良类型 IR 里元组 `seq.get` 下标只可能是 `CONST_INT`，`!= CONST_INT → 不折` 是防御性护栏而非漏折。

</details>

<details>
<summary>💥 影响</summary>

常量元组读保留运行时 `seq.get`（解释器取值 / JIT 发射加载），常量元素无法流入下游二元与比较，分支也无法折掉。属编译期常量折叠收益缺口，非正确性问题。

</details>

---

### 修复方案

<details>
<summary>🛠️ 双路径分工</summary>

- 非 SSA（`--opt`）：const-copy-prop `do_const_tuple_fold`。
- SSA（`--ssa`）：SCCP `eval_insn` `OP_SEQ_GET` 分支。
- 两路径互补；sroa 兜底已含 const-copy-prop（见 gh-157），不受影响。常量元组非分配点、无逃逸判定，本 issue 与逃逸分析无关。

</details>

<details>
<summary>✅ 已实施（const-copy-prop）</summary>

`const_copy_prop.c` 新增 `do_const_tuple_fold`（照 `do_const_range_fold` 写法）：`seq.get <CONST_TUPLE>, <CONST_INT 下标>` 且下标在 `[0, len)` → 替换为元素常量；越界 / 负 / 动态下标不折，运行时错误语义不变；元素类型不限（`is_immutable_const` 已保证不可变）。嵌套元组逐层折（pass 内循环到不动点）；解构 `let (a,b)=t` 实测降级为常量下标 `seq.get`，同一折叠覆盖。死指令清理 ASSERT 白名单补 `OP_SEQ_GET`。顺手修正 `type_allowed_to_prop` 过时注释（原写「don't propagate tuple」，实际允许 tuple/range）。

</details>

<details>
<summary>✅ 已实施（SCCP）</summary>

`sccp.c` `eval_insn` 在 cast 分支后新增 `OP_SEQ_GET`：

- obj/idx 取 lattice；任一 BOTTOM → BOTTOM；任一 TOP → TOP（等工作列表下降）。
- 双 CONST 且 obj 是 `CONST_TUPLE`、idx 是 `CONST_INT` 且在 `[0, len)` → `lv_const(元素)`；其余（非元组对象、越界、负下标）→ BOTTOM 留给运行时。

配套机制无需额外改动：`replace_constants` 把结果 RAUW 成元素常量；`OP_SEQ_GET` 不在 `has_side_effect` 名单 → 死指令由 SCCP 收尾 DCE 清掉。嵌套天然逐层折：外层结果 lattice 即内层 `CONST_TUPLE`，内层 `seq.get` 经工作列表自动跟上；元素常量流入下游二元/比较 → SCCP 接着折分支。

</details>

<details>
<summary>✅ 已实施（fold.c 收敛，2026-12-24）</summary>

折叠核心从两个 pass 抽到共享折叠库 fold.c（与 `klr_fold_binary/unary/cast` 同风格，返回折叠结果或 NULL）：

- `klr_fold_seq_get(obj, idx)`：CONST_TUPLE + CONST_INT 且 `[0,len)` → 元素常量；非元组 / 非 int / 越界 / 负 → NULL。元素是元组内已有不可变常量，直接返回不新建，故无需 module。
- `klr_fold_range_field(range, name)`：CONST_RANGE 的 start/end/step → 对应 bound；其余 → NULL。
- SCCP `OP_SEQ_GET` 与 const-copy-prop `do_const_tuple_fold` / `do_const_range_fold` 均改调 helper，lattice / RAUW 留在各 pass；消除两路径重复逻辑，折叠语义单一事实源。fold.h 共享注释扩为「SCCP, const-copy-prop, simplify」。
- 纯重构行为等价：range 手测 start→1 / end→10 / step→2、get_field 全折尽；tuple 三形态 golden 全 PASS。

</details>

<details>
<summary>✅ 已实施（测试）</summary>

`test/test-ir/test_const_tuple_fold.kl` 三形态 golden：

- no-opt（`--irgen --dump=no-opt-ir`）：const-pool move + seq.get 原貌。
- opt（`--opt --dump=ir`，OPT 前缀）：单层→4 / 嵌套→3 / 分支折掉→10 / str→'b' / 三层嵌套→6 / 中间变量→3；负例动态下标保留运行时读、整体 print 保留元组对象。
- ssa（`--ssa --dump=ssa`，SSA 前缀）：同 opt 终态，钉住 SCCP 路径。

运行用例 `test-run/test_tuple_2.kl`、`test-run/test_sroa.kl` 覆盖折叠后输出不变。

</details>

<details>
<summary>📋 已知差异（另行讨论）</summary>

`uint` 下标须经显式 `int(i)` cast：`--opt` 下 const-copy-prop 的 `check_int_const_cast_valid` 允许值在范围内的变号 cast（折成 `ret 20`）；`--ssa` 下 fold.c `int_result`（line 61）保守拒绝变号 cast，cast 保留 → 下标非常量 → seq.get 不折。属两个 cast 折叠器的既有差异，非本 issue 引入，是否统一另行讨论。

</details>

<details>
<summary>✅ 验证</summary>

- 单测 `lit test_const_tuple_fold.kl` 三条 RUN 全 PASS。
- 嵌套形态实测（`--opt` 与 `--ssa` 一致）：三层 `t[1][0][1]`→6、中间变量 `let u=t[1]; u[0]`→3、外常量内动态 `t[0][i]` 外层折内层保留；运行输出 6/3/2 正确。
- 全量回归（2026-12-24）：`./test-debug.sh` lit 751 过（752 发现，1 unsupported）+ C 18/18；`./test-asan.sh` lit 751 过（1 unsupported）+ C 17/17，无 sanitizer 报错。
- fold.c 收敛重构后复验（2026-12-24）：构建 194/194 无警告；debug 全量 lit 751 过 / 1 unsupported + C 18/18；tuple 三形态 golden 全 PASS；range 手测 start/end/step → 1/10/2，get_field 全折尽。

</details>