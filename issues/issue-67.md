# `break` / `continue` 会越过函数边界找循环（潜伏）

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复（潜伏，2026-12-30 复核确认）—— 缺陷仍在，但被语法挡住不可达；随 lambda 语句块体 / 局部函数一起修
- [x] 复核缺陷与可达性（2026-12-30）：`find_loop_scope()` 仍不停函数边界；两条触发路径均被语法拒绝（实测）
- [ ] `find_loop_scope()` 在 `SCOPE_FUNC` / `SCOPE_ANONY` 停止并报 "break statement must be inside a loop."
- [ ] `get_current_function()` 识别 `SCOPE_ANONY`（lambda 内 `return` 的归属）
- [ ] 语法放开后补正反例测试（lambda 语句块内 break / continue / return）

> 来源：`docs/Koala_TODO.md` §51（2026-11-02，latent）

---

### 详细描述

<details>
<summary><b>🔍 现状</b></summary>

`find_loop_scope()`（`src/parser/parser.c`），被 `parse_break()` / `parse_continue()` 使用，沿 `ps->scope` 向外走直到遇到 `WHILE_BLOCK` / `WHILE_LET_BLOCK` / `FOR_BLOCK`，但**从不在 `SCOPE_FUNC` 或 `SCOPE_ANONY` 停下**。

于是嵌套在循环内的函数体里的 `break` 会找到外层函数的循环并通过检查，irgen 就会跳到**另一个函数的**基本块。

</details>

<details>
<summary><b>🔒 今日为何不可达（2026-12-30 复核更新）</b></summary>

原记录「匿名函数与闭包尚不属于语言」**已过时**：lambda 已落地（`{|x| expr}` / `{|| expr}`，`koala.y:4281 lambda_expr`；`parse_lambda` 在 `parser_expr.c:5860` 进入 `SCOPE_ANONY`）。不可达的真正原因是**语句进不了嵌套函数作用域**：

| 入口 | 现状 | 依据 |
|---|---|---|
| 函数体内定义 `func` | 语法错误 | `stmt` 产生式不含 `func_decl`；实测报 `syntax error` |
| lambda 体 | 只收单个表达式（`value_expr`） | `koala.y:4281`；实测 `{|| break}` 报 `expected an expr.` |
| lambda 内 `if` 表达式分支 | 同样只收 `value_expr` | `koala.y:2994 if_branch` |

实测复现（2026-12-30，`koala -e`）：

- `func f() { while true { func g() { break } } }` → `error: syntax error`
- `while true { let g = {|| break}; break }` → `error: expected an expr.`
- 正常 `while` + `break` / `continue` 行为正确。

</details>

---

### 修复方案

<details>
<summary><b>🛠 与 lambda 语句块体（或局部函数）一起修</b></summary>

触发条件：lambda 体支持语句块，或引入局部函数——在**同一个改动**里一起修，届时才能写出真正的正反例测试：

- `find_loop_scope()`（`parser.c:4584`）的遍历在 `SCOPE_FUNC` / `SCOPE_ANONY` 处停止，返回 NULL，由 `parse_break` / `parse_continue` 报 "break/continue statement must be inside a loop."。
- `return` 通过 `get_current_function()`（`parser.c:327`）解析，它只认 `SCOPE_FUNC`、不停 `SCOPE_ANONY` —— 届时需定 lambda 内 `return` 的归属并让它识别 `SCOPE_ANONY`。
- irgen 侧 `emit_ir_break` / `emit_ir_continue`（`irgen.c:4684` / `4707`）复用同一 `find_loop_scope`，前端守住后 `ASSERT(sc)` 不再可能被跨函数触发；`build_with_exits` 对 lambda 的处理一并确认。
- 测试：lambda 语句块内 `break` / `continue` / `return` 的反例（期望边界诊断），以及正常循环 break/continue 的正例回归。

</details>

<details>
<summary><b>📌 复核决策（2026-12-30）：现在不改代码</b></summary>

- 缺陷真实存在但今日不可达（见上），无用户可触发的错误行为。
- 现在给 `find_loop_scope()` 加边界守卫是**死代码**：合法程序执行不到该分支，无法写测试覆盖守卫本身，不符合「改代码要有对应测试」。
- 语法放开时 `return` 归属、`break` 能否跨 lambda、irgen `with` 退出链都要一起设计，单独先行加 break 守卫修不全。
- 本次仅更新记录：修正过时前提、补实测复现、明确修复触发条件与剩余项。

</details>

<details>
<summary><b>📌 起因</b></summary>

讨论 `if` 表达式里的语句块时读到（该提案未采纳：`if` 表达式保持每分支一个值，只替代 `?:`）。**读代码得出，当时无法复现**。

</details>