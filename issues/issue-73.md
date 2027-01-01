# 73. 可变字面量与 const pool：遗留项

← 返回 [问题列表](issues.summary.md)

- [x] 字面量已不共享；原 Open 4 项中 3 已结（bytes 已修、折叠抉择已失效、空 list 类型已修）
- [x] `stbl_get(inst->stbl, ...)` 调用点审计已结（现存 raw 站点均安全，见 🔗 块）
- [ ] loader / writer const list / dict 死分支：盘点已记录（§3），删除决策与执行待定
- [ ] 根因修法：一个 interned type spec 配多个实例符号，待决定

> 来源：`docs/Koala_TODO.md` §37（2026-11-01）

---

### 详细描述

<details>
<summary><b>✅ 已落地</b></summary>

list 与 map 字面量不再经 const pool 共享。此前全常量的 `[1, 2, 3]`、`{"a": 1}` 或 `list[int](1, 2, 3)` 是 const-pool 对象，`OP_LOADK` / `OP_RET_CONST` 原样交出，于是每次求值返回同一个对象，通过某次结果做的修改会被下一次看到。现在：

- `emit_ir_list`、`emit_ir_map` 与 `emit_list_call` 的常量分支（`irgen.c`）一律发射 `build_intern @list` / `@map`；
- `isel_lower_build_intern`（`isel.c`）不再把全常量 `build_intern` 折叠成常量；
- `emit_ir_tuple` 只在每一项都是不可变常量时才做常量元组（`is_immutable_const`：none、int、uint、float、bfloat16、bool、str，或由它们递归构成的 tuple / range / slice）；否则发射 `build_intern @tuple`。

测试：`test/test-run/test_const_mutable_fresh.kl`（运行期，在旧编译器上失败）与 `test/test-ir/test_const_mutable_ir.kl`（no-opt IR、优化 IR、LIR）。

**2026-12-28 更新**：以上为当时实现；`build_intern` 随后已整体移除，构造路径演化为
list → `new` + `call @list:__init__`（实参展平）、map → `new` + `call @dict:__init__` +
逐键 `seq.set`（重复常量键编译期合并，见 [#19](done/issue-19.md)）、tuple → 常量池 / `build_tuple`。「可变字面量不共享」语义保持不变，测试仍有效。

</details>

---

### 修复方案

<details>
<summary><b>1️⃣ ✅ bytes 字面量仍在共享 —— 已修（见 §83）</b></summary>

当时 irgen 把 `bytes` 字面量包进 `build_intern @bytes`（`INTERN_BYTES`），VM 求值成 pool 数据的
一份拷贝。**2026-12-28 更新**：`build_intern` 已移除，现改为 `bytes.from_bytes(lit)` 静态方法
调用拷贝（`irgen.c`），语义不变 —— `mk_bytes()[0] = 120` 不影响下一次 `mk_bytes()` 的返回值；
`bytes` 常量读回也一致。

测试：`test/test-run/test_bytes_literal_copy.kl`。

</details>

<details>
<summary><b>2️⃣ ✅ `const_copy_prop.c` 常量调用折叠 —— 已失效（2026-12-28 核实）</b></summary>

原记录：对 `list` class 的常量调用用 `klr_const_list` 折叠、`tuple(...)` 用 `klr_const_tuple`，
都没有不可变性检查；需决定改发 `build_intern` 还是断言不可达。

现 `build_intern` 与 `klr_const_list` 均已删除；`const_copy_prop.c`（现位于
`src/klr/opt/const_copy_prop.c`）不再有 list/tuple 常量调用折叠（`do_fold` 对带 CONST 标记的
call 直接 return 0），`klr_const_tuple` 仅用于 irgen 的常量 tuple 字面量路径。
原抉择点已随 op 移除失效，本项关闭。

</details>

<details>
<summary><b>3️⃣ 现已无用的路径</b></summary>

**2026-12-28 更新**：

- `klr_const_list` / `klr_const_map` 已删除（随 `build_intern` 移除）；dict 常量键编译期合并
  已在 [#19](done/issue-19.md) 重写于 `emit_ir_map`（`is_mergeable_key` / `mergeable_key_equal`
  现位于 `src/parser/irgen.c`）。
- `klr_const_tuple` **仍在使用**：`emit_ir_tuple` 的全常量 tuple 进常量池（构造器仅 irgen 调用）。
  消费方已扩展：`const_copy_prop.c` 传播 deeply-immutable 聚合（tuple / range）、
  `sccp_fold.c:548` 折叠常量 tuple 的 `seq.get`。
- loader / writer 的 const list / dict 分支盘点（2027-01-01）：
  - writer 侧 `klc_add_rt_list` / `klc_add_rt_dict`（`klc.c`）**已无调用方**（死函数；仅
    `klc_add_rt_tuple` 被 `write_klc.c:417` 调用）；`klc_add_rt_dict` 内「loadk 模板」注释已过时。
  - `load_module.c:214–227` 的 `KLC_CONST_SHORT_LIST` / `LIST` / `DICT` 分支**已加 `UNREACHABLE()` 护栏**。
  - `modobj.c:325 / 498 / 595` 三处 LIST 分支仍 `__new_const_list`，但**无 DICT 分支**（落 NYI），处理不对称。
  - `klc.c:832 / 1363 / 1950` 三处 LIST / DICT case 仍在。
  - `KLC_CONST_SET` 宏（`klc.h`）全仓库零使用（死宏）。
  字面量已不再产生 const list / dict；上述死分支 / 死函数的删除决策与执行待定。

</details>

<details>
<summary><b>4️⃣ ✅ 空 list 字面量与声明类型 —— 已修（2026-12-30 复测）</b></summary>

原记录：`let l list[int] = []` 失败（`Types of two sides are not matched. lhs: list<j> =/= rhs: list<o>`）：`[]` 没有从声明取元素类型。`list[int]()` 可以。**早于本次改动就存在**（与 [#66](done/issue-66.md) 的同族问题相关）。

**2026-12-30 复测：✅ 已修复**。`parse_list()` 现经 `empty_literal_elem_type()` 从期望类型
（list / Iterable / Sequence 实例）取元素类型：`let l list[int] = []`、`return []`、
`return ([], 1)` 对 `(list[int], int)`、调用实参 `take([])`、嵌套 `[[1,2],[]]` 均通过。
同族 [#119](issue-119.md) 第 7 项同日关闭。

</details>

<details>
<summary><b>🔗 同日修复的相关项 + 仍开放的根因</b></summary>

实例类型（如 `Iterable[str]`）只有一个 interned type spec，但 `find_or_add_instance()` 会**按符号表**创建实例（例如包的 klc 加载时一个、正在编译的模块里一个），`stbl_add_instance()` 把共享 type spec 的 `sym_id` 指向最后一个。于是对 `Iterable[str]` 的 `for` 循环在 irgen 里崩溃（"Why goes here?"）：parser 在另一个实例上实例化了 `iter`。

`get_iter_func()`（`irgen.c`）现在通过 `get_instance_method()` 取方法，按需实例化；回归测试 `test/test-run/test_ext_instance_shared.kl`（配 `test/test_pkg/pkg4`）。

**调用点审计已结（2027-01-01）**：现存 `stbl_get(inst->stbl, ...)` raw 站点均安全 ——
`irgen.c:155`（已加「只填未填槽位」守卫）、`parser_expr.c:1749 / 1772`（`get_instance_method`
按需实例化访问器自身）、`parser_expr.c:1856`（`get___init___instance`，同样按需实例化）。

同日第二例：`std/os` / `std/fs` 有了 `(int, int)?` 返回后，它们的 klc 加载也创建了 `Sequence[int]` 实例，`_add_instance_used_intf_to_trait()` 在模块自己的 `Sequence[int]` 上断言（`test-run/test_intf_ext_generic_inherit.kl`）：`KlrExtTrait` 是按名字找到的，所以两个实例共用它。现在只在 trait 尚未填的槽位上填（`klr_set_ext_intf()`）。

两者都是「一个 interned type spec 配多个实例符号」的症状；**根因修法（一个 type spec 一个实例）仍待决定**。

</details>