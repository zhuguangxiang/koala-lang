# gh-179. koalac 段错误：语法错误 NULL 传播——case_body 空表达式与元组赋值目标 NULL 元素

→ [返回索引](../issues.summary.md)

- [x] 修复 `case_body: expr` 对 NULL `$1` 的解引用 —— **已修复（2026-12-28）**：补 `if ($1)` 防护，NULL 时经 `case_body_single(NULL)` 保留空体块（下游 `case_clause_new` / `free_stmt_list` 均兼容）。复测 `let a = 1\nswitch a { case 1: 1 + }` 报 `expected an expr.`（255）
- [x] 修复 `is_noreturn_call` 对 NULL callee 的解引用 —— **已修复（2026-12-28）**：parser.c 补 `lhs` NULL 检查。复测 `func main() { (a, b + ) = (1, 2) }` 报 `expected an expr.` + `expected ')'.`（255）
- [x] 同族 NULL 传播加固 —— **已完成**：`tuple_expr` 两分支与元组赋值目标的 `vector_push_back($2, &$4)` 补 `if ($4)`；`call_expr` 三分支与 `index_expr` 两分支不再把 NULL 子表达式包装成 call/index（NULL 时 `free_expr_list($3)` 并返回 NULL）；`primary_expr NOT` 对齐相邻 `'?'` 分支的 NULL 防护
- [x] 补回归测试并三套全量回归 —— **已完成**：新增 `test/test-kl/test_syntax_null_guard.kl`（TUPLE/CASE/RHS 前缀）；三套回归 lit 各 738 过 / 4 unsupported / 0 失败、ctest 18/18/17，bison 零冲突，release/asan 二进制崩溃探针复测全绿

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

两个语法错误输入使 `koalac --cgen` 段错误（exit 139）：

```koala
let a = 1
switch a { case 1: 1 + }
```

```koala
func main() { (a, b + ) = (1, 2) }
```

</details>

<details>
<summary><b>🧭 根因（gdb 实证）</b></summary>

同一族「语法错误 NULL 传播」缺陷，两个崩溃点：

1. `case_body: expr` 动作里 `stmt_set_loc(s, $1->loc)` 直接解引用（修复前 koala.y:3259，全文件唯一一处无防护的 `$N->`）；`1 +` 经 `add_expr '+' error` 归约为 NULL 后触发。
2. `is_noreturn_call`（修复前 parser.c:1957）检查了 `!exp` 但未检查 `((CallExpr *)exp)->lhs`；元组赋值目标里的 NULL 元素（`expr_list` 错误恢复产生式）经包装后到达语义遍历触发。

潜在同族（未逐一实证、本次一并加固）：`tuple_expr` / 元组赋值目标把 NULL 元素压入向量；`call_expr` / `index_expr` 把 NULL 子表达式包装成节点；`primary_expr NOT` 与相邻 `'?'` 分支防护不一致。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [gh-178](issue-gh-178.md)：同批修复的 `func_decl` NULL proto 崩溃。
- [issue-154](issue-154.md)、[issue-155](issue-gh-155.md)：缺分号变体（已归档）；[gh-140](issue-gh-140.md)：缺右值变体（已归档）。
- GitHub: zhuguangxiang/koala-lang#179。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法</b></summary>

- `case_body: expr` 补 `if ($1)`，NULL 时 `case_body_single(NULL)` 保留空体块；
- `is_noreturn_call` 取出 `lhs` 先判 NULL 再取 `sym`；
- `tuple_expr` / 元组赋值目标：`if ($4) vector_push_back(...)`（与 `expr_list` 既有风格一致）；
- `call_expr` / `index_expr`：`if ($1 == NULL)` 时释放实参/下标表并返回 NULL，否则正常构造（与 `'?'` 分支写法对齐）；
- `primary_expr NOT`：同款 NULL 防护。

</details>

<details>
<summary><b>🧪 测试</b></summary>

`test/test-kl/test_syntax_null_guard.kl`：元组赋值目标 `(a, b + ) = (1, 2)`（TUPLE 前缀）、`case 1: 1 +`（CASE 前缀）；RHS 前缀 6 条连续 CHECK 锁定全部 `expected an expr.` 诊断数——任一点崩溃都会使后续诊断静默、filecheck 失败。注意 switch 臂错误恢复会吞掉下一个单行函数的收尾 `}`，测试里以 `after_switch` 缓冲函数吸收，保证后续变体仍被诊断。

</details>
