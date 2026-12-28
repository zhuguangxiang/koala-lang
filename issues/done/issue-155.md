# 155. 单行块内 var/let 声明缺分号致解析器 NULL 解引用段错误（应报语法错误）

← [返回问题索引](../issues.summary.md)

- [x] 已修复：`local` 规则 `var_decl semi`/`let_decl semi` 两分支补 `if ($$)` NULL 防护（同 issue-154）；缺分号现报语法诊断（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 698/698 + ctest 14/14
- [x] 回归后已恢复（2026-12-28）：实施 [#7](../issue-7.md) 时发现本修复**从未进入 git 历史**（全历史含 checkpoint 均无防护、`test_missing_semi.kl` 从未入库，`func main() { let x int }` 在 HEAD 仍 SIGSEGV），疑似只改在工作区后被回退。已随 #7 一并恢复防护并重建 `test_missing_semi.kl`（LOCALVAR/LOCALLET prefix）。注意语义变化：#7 补产生式后 `func main() { var x int }` **转为合法**（无初始化尾置 var 声明），不再是错误用例；`let x int` 仍报 `expected '='.`，`var x int print(x)` 仍报 `expected ';' or '='.`，均不崩；debug lit 732/732

---

### 详细描述

<details>
<summary>🔍 现象</summary>

单行块内 `var`/`let` 声明、最后一个声明后缺少分号（`}` 前无终结符）时，编译器在语法动作里对 NULL 解引用，直接段错误（exit 139），无诊断：

```koala
func main() { var x int }
func main() { let x int }
```

与 issue-154（类体字段）同源，但位置在 `local` 规则。带初始化器（`var x = 1` / `let x = 1`）时错误恢复路径不同，正常报 `syntax error`，不崩溃。

</details>

<details>
<summary>🧭 根因</summary>

- `local : var_decl semi`（koala.y:2669）与 `local : let_decl semi`（koala.y:2664）的动作 `var_set_where($$, VAR_LOCAL)` 无 NULL 防护。
- 缺 `semi` 触发错误恢复，`$1` 为 NULL；宏 `((VarDeclStmt *)stmt)->where = _where;`（include/parser/ast.h:537）写 NULL+偏移 → SIGSEGV。
- 对照：`koala.y:206` `let_else_stmts` 的 `decl` 来自 `stmt_from_var_decl`（恒非 NULL），安全。

</details>

<details>
<summary>📊 边界对照（debug 实测）</summary>

| 写法 | 修复前 | 修复后 |
|---|---|---|
| `func main() { var x int }` | ❌ SIGSEGV(139) | ✅ `expected ';' or '='.`(255) |
| `func main() { let x int }` | ❌ SIGSEGV(139) | ✅ `expected '='.`(255) |
| `func main() { var x = 1 }` | ✅ syntax error(255) | ✅ 不变 |
| `func main() { const x = 1 }` | ✅ syntax error(255) | ✅ 不变 |

</details>

---

### 修复方案

<details>
<summary>✅ 已实施修复与验证</summary>

`src/parser/koala.y` 的 `local` 规则两分支补 NULL 防护，与 issue-154 的 `field_decl` 一致：

- `let_decl semi`、`var_decl semi`：`if ($$) var_set_where($$, VAR_LOCAL);`

debug 全量回归 lit **698/698** + ctest **14/14**。

</details>

<details>
<summary>🧪 新增测试（已添加）</summary>

并入 `test/test-kl/test_missing_semi.kl`（多 RUN 行 + `--check-prefix`，与 issue-154 共用一个文件）：

- `LOCALVAR`：`func main() { var x int }` → `expected ';' or '='`。
- `LOCALLET`：`func main() { let x int }` → `expected '='`。

</details>

<details>
<summary>🔗 关联</summary>

- [issue-154](issue-154.md)：类体字段缺分号同类崩溃（`field_decl`，已修复归档）。
- [issue-7](../issue-7.md)：单行块里 `let` 解析失败（同属单行/ASI 主题，不同缺陷）。

</details>
