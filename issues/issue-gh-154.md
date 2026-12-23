# gh-154. return 脱离函数作用域致 parse_return 空指针 SIGSEGV（顶层 if/for/while 体内 return）

← 返回 [问题列表](issues.summary.md)

- [ ] 修复 `parse_return` 对 `get_current_function()` 返回 NULL 的防护：return 脱离函数作用域时干净报错而非 SIGSEGV（镜像 `parse_break`/`parse_continue` 的 `find_loop_scope` 守卫）
- [ ] 新增回归测试（顶层 `if`/`for`/`while` 体内 return 应报「return statement must be inside a function.」且不崩溃）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

顶层控制流（`if` / `for` / `while`）体内出现 `return` 时，编译器不是干净报错，而是 **SIGSEGV（core dumped）**。最小复现（整文件即一行）：

```koala
if true { return }
```

`koalac --cgen --fusion --tail-call --write-klc --inline` 与 `koala`（派生 koalac）均崩溃，退出码 139。debug / release 构建皆现。

gdb 栈：

```
#0 parse_return  src/parser/parser.c:4114   TypeSpec *fn_ret = fn_sym->ret;  (fn_sym == NULL)
#1 parse_stmt    src/parser/parser.c:4660
#2 parse_block   src/parser/parser.c:1990
#3 parse_if      src/parser/parser.c:2332
#4 parse_stmt    src/parser/parser.c:4660
#5 kl_parse_ast  src/parser/parser.c:5408
#6 compile       src/parser/koalac.c:622
#7 main          src/parser/koalac.c:756
```

</details>

<details>
<summary><b>🧩 根因</b></summary>

`parse_return`（parser.c:4109）取 `FuncSymbol *fn_sym = get_current_function(ps)` 后**无条件解引用** `fn_sym->ret`（4114 行）。`get_current_function`（parser.c:327）沿作用域链找最近的 `SCOPE_FUNC`，找不到返回 NULL。

正常函数体由 `parse_func_decl`（parser.c:2093）先 `enter_scope(SCOPE_FUNC)` 再 `parse_block`，故函数体内 return 的 fn_sym 非空。但**顶层** `if`/`for`/`while` 语句也在 `kl_parse_ast` 的语义遍历里被 `parse_stmt → parse_if/parse_for/parse_while → parse_block` 处理，其体内的 return 到达 `parse_return` 时作用域链上**没有 SCOPE_FUNC**（处于模块级），fn_sym == NULL → 空指针解引用崩溃。

对照：`parse_break`/`parse_continue`（parser.c:4594/4604）用 `find_loop_scope(ps)` 判空，NULL 时 `kl_error(..., "break/continue statement must be inside a loop.")` 干净报错。**return 缺同类的函数上下文守卫**。irgen 的 `build_return`（irgen.c:3000-3001）同样无条件解引用 `get_current_function(ps)->ret`，是同一缺口的下游镜像。

</details>

<details>
<summary><b>🧪 波及范围（实测，debug 构建）</b></summary>

| 输入（整文件） | 结果 |
|---|---|
| `if true { return }` | **SIGSEGV 139** |
| `for v in [1] { return }` | **SIGSEGV 139** |
| `while true { return }` | **SIGSEGV 139** |
| `func f() int { return 1 }` + `if true { return }` | **SIGSEGV 139**（存在合法函数也不影响顶层 if-return 崩溃）|
| `return` / `return 0`（裸顶层） | 255「syntax error」（语法层拒绝，未到语义遍历）|
| `break` / `continue`（裸顶层） | 255「syntax error」 |
| `{ return }`（裸顶层花括号） | 255「expected key:value pairs」（顶层 `{` 按 dict 字面量解析，另一路径）|

即：凡 return 落入**顶层控制流体**而被语义遍历到的路径都崩溃；裸顶层 return 被语法层提前拒绝故不崩。

</details>

<details>
<summary><b>🔗 触发背景与关联</b></summary>

最初在编写 gh-153 的 GC 回归测试时，误用保留关键字 `as` 作变量名（`var as = 0`）引发级联解析错误，错误恢复使后续 return 脱离函数作用域而崩溃。进一步排查发现**更干净的最小复现是顶层 `if true { return }`**，与关键字无关——根本缺陷是「return 脱离函数上下文未被拦截」。

关联（均不同缺陷）：
- issue-64（gh-40）第 3 项：关键字作名字时**报错文案**应提示「X 是关键字」（诊断 UX，非崩溃）。
- issue-67（gh-44）：`break`/`continue` 越过函数边界找循环（**潜伏**，今日不可达，随闭包/局部函数一起修）；其中已提及 return 经 `get_current_function()` 解析、需确认对 `SCOPE_ANONY` 也停。本单是**今日可达**的 return 空指针崩溃，独立跟踪。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修复</b></summary>

1. **前端守卫（主修复）**：`parse_return` 镜像 `parse_break`——取 `fn_sym = get_current_function(ps)` 后判空，NULL 时 `kl_error(stmt->loc, "return statement must be inside a function.")` 并 `return`，不再解引用。
2. **下游防护**：irgen `build_return`（irgen.c:3000）同样对 `get_current_function(ps)` 判空兜底（前端已拦截后理论上不可达，作防御）。
3. **回归测试**：新增 `test/test-kl/test_return_outside_func.kl`（`// RUN: ! koalac %s 2>&1 | filecheck %s`），覆盖顶层 `if`/`for`/`while` 体内 return，CHECK 干净报错文案、断言不崩溃；与既有 `test_syntax_recovery.kl`/`test_for_header_recovery.kl` 同风格。
4. 与 issue-67 的 `SCOPE_ANONY`（闭包/局部函数）议题协调：守卫应认可合法的最近函数作用域（含匿名函数），避免误伤闭包内 return。

</details>

<details>
<summary><b>📌 备注</b></summary>

- 纯编译器前端健壮性修复，不涉及运行时/GC。
- 复现探针留存 `/tmp/r4.kl`（`if true { return }`）、`/tmp/r6.kl`、`/tmp/r8.kl`、`/tmp/r11.kl`；gdb 栈见上。

</details>