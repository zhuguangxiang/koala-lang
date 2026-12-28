# 7. 单行块里 `let` 解析失败

← 返回 [问题列表](../issues.summary.md)

- [x] 已修（2026-12-28）—— `block` 补 8 条「尾置声明」产生式（`let`/`var`/`const`/`tuple` × 单独 / `local_list` 前缀），单行块尾置声明在 `if`/`for`/`while`/`loop`/裸块/函数体全部可用；bison `-dvt` 零冲突，传统与 `-O`（SSA）双流水线回归一致
- [x] 伴随修复（2026-12-28）—— 实施中发现 [#154](issue-154.md) / [#155](issue-155.md) 的 NULL 防护**从未进入 git 历史**（修复丢失，三个复现仍段错误），本次一并恢复并重建 `test_missing_semi.kl`
- [x] 诊断质量已修（2026-12-28）—— 新增 `ParserState.err_loc`/`err_token`，`yyerror`（原为空操作宏）记录出错 lookahead 的位置与 token；`top_stmt: error` 与 `parser.c` 兜底均改用该位置：`if` 缺块报出错 token 处（原 `1:1`）、未闭合块报 `{` 处行列（原无行列）；兜底文案按出错 token 区分——真 EOF 才报 `unexpected end of file.`，否则报 `syntax error.`（原一律误报 EOF）；3 个新负向测试钉住

---

### 详细描述

<details>
<summary><b>🔍 现象（修复前）</b></summary>

```
for i in range(2) { let _x = 1 }
```

报 `error: unexpected end of file.`（**无行号**）。范围比标题更宽：不限于 `for`、不限于 `let`——`let`/`var`/`const`/tuple 解构 × `if`/`for`/`while` 等任意块包裹，只要**单行块内最后一条语句是声明且缺尾随 `;`** 即语法失败。`if`/`while` 版报 `1:1: syntax error`。

每条声明自带 `;` 时一切正常（`{ let a = 1; let b = 2; print(a + b) }`），多行块（换行触发 ASI）也正常；缺口只在「块尾声明缺终结符」这一种形态。

</details>

<details>
<summary><b>🧠 根因</b></summary>

`semi` 只有两个来源：字面 `';'`，或词法器在换行上按 ASI 补发。单行块内两者皆无。

`block`（`src/parser/koala.y`）专门为「最后一条语句不带终结符」写了 `expr`/`assignment`/`return_stmt`/`jump_stmt` 的产生式，**唯独漏了声明类**；声明只能经 `local` 进块，而 `local` 每条产生式都以 `semi` 结尾。属产生式集合漏了一类，不是词法缺陷。

</details>

<details>
<summary><b>📊 边界对照（修复后实测）</b></summary>

| 写法 | 修复前 | 修复后 |
|---|---|---|
| `for i in range(2) { let _x = 1 }` | ❌ 无行列 EOF 错 | ✅ |
| `if true { let a = 1 }` / `while` / `loop` 同形 | ❌ `1:1: syntax error` | ✅ |
| `var`/`const`/`let (a, b) = (1, 2)` 尾置 | ❌ | ✅ |
| `{ let a = 1; }`、多行块、`{ print(i) }` | ✅ | ✅ 不变 |
| `func main() { var x int }`（无初始化器尾置 var） | ❌ SIGSEGV（#155 回归） | ✅ **转为合法**（var 无初始化声明本可尾置，见「语义变化」） |
| `func main() { let x int }` | ❌ SIGSEGV | ✅ 报 `expected '='.`（let 必须有初始化器） |
| `if true { let a = }`（残缺初始化器） | ❌ | ✅ 报 `expected an expr.`，不崩 |

**语义变化**：`{ var x int }` 从「语法错误/段错误」变为合法声明——这是新产生式的合理推论（`var x int` 本就是合法的无初始化声明，多行写法一直可用），不是误放行。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施（2026-12-28）</b></summary>

`src/parser/koala.y` 的 `block` 在 `'{' local_list error` 之前补 8 条产生式：

```
'{' let_decl '}'   '{' var_decl '}'   '{' const_decl '}'   '{' tuple_decl '}'
'{' local_list let_decl '}'   '{' local_list var_decl '}'
'{' local_list const_decl '}'   '{' local_list tuple_decl '}'
```

动作要点：

1. `let`/`var` 照抄 `local` 调 `var_set_where($N, VAR_LOCAL)`；`const`/`tuple` 不调（与 `local` 一致）。
2. **全部动作带 `if ($N)` NULL 防护**——声明的错误产生式返回 `$$ = NULL`，`var_set_where` / `vector_push_back` 均须跳过，否则把 #155 那类段错误引入新路径。
3. 无需补 `stmt_set_loc`：与 `expr` 不同，各声明产生式内部已自设位置（`lloc(@1, @N)`），无 lineinfo 缺失。
4. 比原建议多覆盖 `tuple_decl` 2 条：`{ let (a, b) = (1, 2) }` 实测同样失败，一并补齐。

伴随恢复（同文件）：`local` 的 `let_decl semi`/`var_decl semi` 与 `field_decl` 三分支的 `if ($$)` NULL 防护（#154/#155 丢失的修复）。

</details>

<details>
<summary><b>✅ 验证</b></summary>

- `bison -dvt`：基线与改后均 **0 shift/reduce、0 reduce/reduce**。
- 新增 `test/test-run/test_single_line_block_decl.kl`：正向覆盖 for/if/while/loop/裸块/嵌套块/函数体的尾置 let/var/const/tuple、作用域不外泄、无初始化尾置 var、对照组；两条 RUN 分别跑传统与 `-O`（SSA）流水线，输出一致。
- 重建 `test/test-kl/test_missing_semi.kl`：5 个 prefix（FIELD/LOCALVAR/LOCALLET/BLOCKERR/TUPLEERR）钉住 #154/#155 与本条错误路径「报诊断而非段错误」。
- 诊断质量修复新增 3 个负向测试：`test_syntax_error_loc.kl`（缺块报出错 token 处 `9:9`）、`test_syntax_error_eof.kl`（未闭合块报 `{` 处 `8:19`）、`test_syntax_error_missing_block.kl`（`for` 缺块报出错 `let` 处 `10:23`，文案 `syntax error.`）。
- 块上下文覆盖复核：`with` 体、case **块体**、let-else 块的尾置声明均可用（均复用同一 `block` 非终端，自动覆盖）；单语句 case 体（`case 1: var y int`）**按设计不接受声明**（`case_body` 无声明产生式，带 `;` 同样拒绝，修复前后一致），非缺口。
- 全量回归（含诊断修复后复跑）：debug/release/asan lit 均 **735 通过 / 0 失败 / 4 不支持**（4 项为既有 not implemented 标记），ctest 18/18（debug、release）、17/17（asan）。

</details>

<details>
<summary><b>🛠 诊断质量修复（2026-12-28，剩余项闭环）</b></summary>

两条糟糕报错路径的根因与修法：

1. **`top_stmt: error` 位置落起点**：bison 错误恢复时把被弹出符号的位置合并进 `error` token 的 location，`loc(@1)` 因此是被跳过语句的**起点**（整句从 1:1 开始即报 1:1）。修法：`yyerror` 宏（原 `((void)0)`）改为把 bison 传入的 lookahead 位置记入新字段 `ParserState.err_loc`（`include/parser/parser.h`），`top_stmt: error` 改报 `ps->err_loc`——即出错 token 本身。
2. **兜底无行列**：`yyparse` 返回 1 且零报错（恢复耗尽输入而中止）时，`parser.c` 兜底只带文件名。修法：`err_loc.line > 0` 时改用 `kl_error(ps->err_loc, ...)`，带行列与源码行；`err_loc` 未设置时保留原兜底。
3. **兜底文案误导**：恢复失败时 bison 不断丢弃 token 直到输入耗尽才中止，任何不可恢复错误最终都「看起来像 EOF」，故旧文案一律 `unexpected end of file.`——缺块这类文件尚有内容的错误被误报为 EOF。修法：`yyerror` 同时记录出错 token（`ps->token` 即当时 lookahead）到新字段 `err_token`，词法 `<<EOF>>` 规则置 `token = 0` 标记真 EOF；兜底据此分措辞：`err_token == 0` 才报 `unexpected end of file.`，否则报 `syntax error.`（位置均指向出错处）。

实测对照（修复前 → 修复后）：

| 输入 | 修复前 | 修复后 |
|---|---|---|
| `if true print(1)`（缺块） | `1:1: syntax error` | `1:9: syntax error`（指向 `print`） |
| `for i in range(2) {`（未闭合到 EOF） | 无行列 EOF 错 | `1:19: unexpected end of file.`（指向未闭合的 `{`，真 EOF 保留原文案） |
| `for i in range(2) let x = 1`（缺块） | 无行列 EOF 错 | `2:23: syntax error.`（指向出错的 `let`，非 EOF 不再误报 EOF） |

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#154](issue-154.md) / [#155](issue-155.md)：同一构造的 NULL 解引用段错误。本次发现其修复**从未提交**（git 全历史含 checkpoint 均无防护、`test_missing_semi.kl` 从未入库），已随本条一并恢复，详见两页的回归记录。
- #167 / #174：语句缺 lineinfo 的同类问题；本修法第 3 点已避免新增此类缺陷。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-21 记录，未给出修法。

2026-12-28 复核定位根因（`block` 产生式漏「尾置声明」一类），实施 8 条产生式 + NULL 防护并补双测试；期间发现并恢复 #154/#155 丢失的修复。同日修复剩余的诊断质量缺陷（`err_loc` 记录出错 lookahead，`top_stmt: error` 与 EOF 兜底均指向出错 token），补 3 个负向测试，复核 with/case/let-else 块覆盖无缺口；三套回归全绿，全部闭环，归档至 `done/`。

</details>