# 25. 全局 trait 类型变量经 `is` 收窄后使用，ir_cast panic

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复 —— 与 [#23](issue-23.md) 合并修复，同一处 shadow LOAD 守卫，`44b1c754`（2026-11-22）落地
- [x] 回归测试已落地 —— 未新建 `test_global_trait_narrow.kl`，trait `is` 收窄形态并入 `test/test-run/test_narrow_global.kl` 覆盖

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

全局变量声明为 trait 类型，在函数里用 `is` 收窄后调用其方法，编译崩溃：`panic: 'ir_cast' op requires a reg value or const`。

- 同一代码把变量改成**局部变量**则正常。
- **不做 `is` 收窄**（直接调用 trait 方法）也正常。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```
trait S { func t() str }
class A : S {
    pub func t() str = "a"
}
let g S = A()
func main() { if g is A { print(g.t()) } }
main()
```

→ `panic: 'ir_cast' op requires a reg value or const`；把 `let g S = A()` **移进 `main()`** 即输出 `a`。

</details>

<details>
<summary><b>🧠 初步分析</b></summary>

与 [#23](issue-23.md) **同一根因位置** —— `emit_ir_ident` 的 `SYM_SHADOW_VAR` LOAD 路径对全局变量直接取 `origin->ir_val`（`KLR_VALUE_GLOBAL`）送 `klr_build_cast`，未先 `klr_build_get_global` 加载。

#23 是**可选类型判空收窄**，本条是 **trait 类型 `is` 收窄**，触发的是同一条 cast 路径。

</details>

<details>
<summary><b>💥 影响与绕法</b></summary>

所有「全局 trait 类型值 + `is` 收窄」的写法不可用。

写库时的绕法：把 trait 类型的值放在**局部变量或对象字段**里（字段访问后收窄已验证正常），不要放在模块级全局。

> **2026-12-28 注**：修复后该绕法不再必要，全局 trait 变量收窄已可用；且字段路径也在同一次改动里补齐了 `klr_build_get_field`（当时的「字段正常」是绕法成立的依据，现属实现保证而非巧合）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法（原文）</b></summary>

**与 [#23](issue-23.md) 合并修复** —— shadow LOAD 对 `VAR_SCOPE_GLOBAL` 先 `klr_build_get_global` 再按需 cast。

</details>

<details>
<summary><b>🛠 已实施（2026-11-22，`44b1c754`）</b></summary>

按合并方案落地，与本单无关的额外分支见 [#23 的「已实施」](issue-23.md)。`src/parser/irgen.c:594` 现为：

```c
if (var_sym->scope == VAR_SCOPE_GLOBAL) {
    val = klr_build_get_global(&bldr, origin->ir_val);
} else if (var_sym->scope == VAR_SCOPE_FIELD) { ... }
else { val = origin->ir_val; }
```

trait `is` 收窄与可选判空收窄走的是同一个 `EXPR_CTX_LOAD` + `!type_is_optional(ts)` 分支，故一次改动同时结掉两单。

</details>

<details>
<summary><b>🧪 测试（实际落地）</b></summary>

原文建议新建 `test/test-run/test_global_trait_narrow.kl`，**实际未新建该文件**，改为并入同提交新增的 `test/test-run/test_narrow_global.kl`，其中 trait `is` 收窄覆盖：

- 全局 trait 变量：`let gs S = A()` → `if gs is A { print(gs.t()) }`；
- 类字段：`var s S = A()` → `if s is A { print(s.t()) }`；
- 局部/参数对照组：`func local(s S, o int?)` 内 `if s is A`；
- 否定形态：`if !(gs is A) { ... } else { print(gs.t()) }`（else 分支收窄）。

</details>

<details>
<summary><b>🧪 验证（2026-12-28 复核）</b></summary>

koala 0.579.0（build 606）与 HEAD（`52235ec9`）debug 构建，traditional（`koala`）与 SSA（`koala -O`）两条流水线一致：

- 本单最小复现（`trait S` / `class A : S` / `let g S = A()` / `if g is A { print(g.t()) }`）→ 两条均输出 `a`，**无 panic**；
- `test_narrow_global.kl` 整跑：两条均为 14 行输出，与 14 条 `CHECK` 逐行相符，含上述四处 trait 收窄用例。

> 流水线名的对应关系见 [#23 的现象注](issue-23.md)：当年的 `--ssa` 现由 `koala -O` 选择。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#23](issue-23.md)：同根因主单，两份记录同期结案。
- 发现于 2026-11-22 的 kparse CST 节点模型选型探针（trait 类型 + `is` 分派）。**kparse / klex 已于 `d47b8b00`（2026-11-25）整体迁出本仓库为独立仓库**，故「kparse 已按绕法设计（节点值只存在于局部与字段中）」这一约束对本仓库不再适用；该绕法在修复后也已无必要。

</details>
