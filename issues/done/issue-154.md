# 154. 单行类体字段缺分号致解析器 NULL 解引用段错误（应报语法错误）

← [返回问题索引](../issues.summary.md)

- [x] 已修复：`field_decl` 三分支补 `if ($$)` NULL 防护（与 `prefix_field_decl` 一致）；缺分号现报 `expected ';' or '='.` 语法诊断（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 696/696 + ctest 14/14
- [x] 回归后已恢复（2026-12-28）：实施 [#7](../issue-7.md) 时发现本修复**从未进入 git 历史**（全历史含 checkpoint 均无防护、`test_missing_semi.kl` 从未入库，`class A { var x int }` 在 HEAD 仍 SIGSEGV），疑似只改在工作区后被回退。已随 #7 一并恢复防护并重建 `test_missing_semi.kl`（FIELD prefix）；实测报 `expected field-decl or method-decl.`（exit 255，不崩），debug lit 732/732

---

### 详细描述

<details>
<summary>🔍 现象</summary>

单行类体、最后一个字段声明后**缺少分号或换行**（即 `}` 前无语句终结符）时，编译器在语法动作里对 NULL 解引用，直接段错误（core dumped），无任何诊断：

```koala
class P { pub var x int }
func main() { print(1) }
```

`koalac --cgen --write-klc` → SIGSEGV。把类体改成多行（换行触发 ASI 补分号）或显式加 `;` 即正常。**与类是否有构造函数无关**。

</details>

<details>
<summary>🧪 最小复现与崩溃栈</summary>

最小触发只需类声明本身（main 甚至不使用该类）：

```koala
class P { pub var x int }
func main() { print(1) }
```

ASan 版 koalac 栈（WRITE 到 `0xa0` = NULL + 结构体成员偏移）：

```
#0 yyparse        src/parser/koala.y:2369
#1 new_parser_state src/parser/parser.c:5466
#2 compile        src/parser/koalac.c:520
#3 main           src/parser/koalac.c:691
```

`koala.y:2369` 位于 `field_decl : var_decl semi` 的动作 `var_set_where($$, VAR_FIELD);`。

</details>

<details>
<summary>🧭 根因</summary>

- `field_decl` 规则要求 `var_decl semi`。输入 `... int }` 在 `int` 后缺 `semi`，触发语法错误恢复，`var_decl` 的语义值 `$1` 为 NULL。
- 动作 `var_set_where($$, VAR_FIELD)` 无 NULL 防护；`var_set_where` 是宏 `((VarDeclStmt *)stmt)->where = _where;`（`include/parser/ast.h:537`），直接写 NULL+0xa0。
- 对照：同文件 `prefix_field_decl` 的 `access field_decl` 分支已有 `if ($$) stmt_set_prefix($$, $1);` 防护，`field_decl` 三个分支却都没有。

</details>

<details>
<summary>📊 边界对照（release 实测）</summary>

| 写法 | 结果 |
|---|---|
| `class P { pub var x int }`（单行无分号） | ❌ SIGSEGV（koala.y:2369） |
| `class P { pub var x int; }`（单行有分号） | ✅ 编译通过 |
| 多行类体（`int` 后换行，ASI 补分号） | ✅ 编译通过 |
| 无 `__init__` + `P()`（多行，`--cgen`） | ✅ 运行输出 nil（合成默认构造器正常） |
| 无 `__init__` + `P(1)`（多行） | ✅ 正确报错 `too many arguments in function call` |
| 显式空 `__init__() {}` + `P()`（`--cgen`） | ✅ 运行输出 nil |

</details>

<details>
<summary>⚠️ 排查澄清（两个假象）</summary>

1. **「缺少构造函数应报错」**：缺构造函数本身不崩溃。`P(1)` 无 `__init__` 会正确报「too many arguments」；`P()` 走 parser 合成的默认构造器（`parser.c:3448`）正常运行。原始崩溃的真因是**单行类体缺分号**，不是构造函数。
2. **「空 `__init__` 运行时段错误」**：是 `--write-klc` 未带 `--cgen` 产出**纯元数据空 klc** 的假象（加载器对 `code_index=-1` 的方法条目 `ASSERT(_co)` 失败 / release 段错误）。带 `--cgen` 后全部正常。该 CLI 陷阱已记录于 [issue-148](issue-148.md)。

</details>

---

### 修复方案

<details>
<summary>🛠 建议修法（最小健壮性修复）</summary>

给 `koala.y` 的 `field_decl` 三个分支补 NULL 防护，与既有 `prefix_field_decl` 一致：

- `var_decl semi`：`if ($$) var_set_where($$, VAR_FIELD);`
- `let_decl semi`：同上
- `LET ID optional_type semi`：`stmt_from_var_decl` 结果同样判空后再 `var_set_where`

缺 `semi` 时应由错误恢复产出正常语法诊断（而非 NULL 解引用）。可选增强：让 `var_set_where` 宏自身 NULL-safe。是否进一步允许「`}` 前省略末尾分号」属语法设计决策，另行讨论，不在本最小修复内。

</details>

<details>
<summary>✅ 已实施修复与验证</summary>

`src/parser/koala.y` 的 `field_decl` 三个分支补 NULL 防护，与既有 `prefix_field_decl` / 全局变量分支一致：

- `var_decl semi`、`let_decl semi`：`if ($$) var_set_where($$, VAR_FIELD);`
- `LET ID optional_type semi`：`stmt_from_var_decl` 结果判空后再 `stmt_set_loc` + `var_set_where`（`stmt_from_var_decl` 恒非 NULL，此分支为对称防御）。

实测：`class P { pub var x int }` 现报 `error: expected ';' or '='.`（exit 255，不再 SIGSEGV）；`pub let x int` 报 `expected '='.`。debug 全量回归 lit **696/696** + ctest **14/14**。

</details>

<details>
<summary>🧪 新增测试（已添加）</summary>

并入 `test/test-kl/test_missing_semi.kl`（多 RUN 行 + `--check-prefix`，与 issue-155 共用一个文件）：

- `CLASSVAR`：`class P { pub var x int }` → `expected ';' or '='`。
- `CLASSLET`：`class P { pub let x int }` → `expected '='`。

均验证编译器产出语法诊断且非崩溃退出（lit ShTest pipefail 下 `!` 要求 koalac 非零退出 + filecheck 命中诊断）。

</details>

<details>
<summary>🔗 关联</summary>

- [issue-7](../issue-7.md)：单行块里 `let` 解析失败（同属单行/ASI 主题，不同缺陷）。
- [issue-27](../issue-27.md)：参数/实参列表右括号前换行被 ASI 插分号报错。
- [issue-148](issue-148.md)：`--write-klc` 不带 `--cgen` 静默产出空 klc（本次排查踩中的 CLI 陷阱，已修复归档）。

</details>