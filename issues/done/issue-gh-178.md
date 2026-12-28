# gh-178. koalac 段错误：func 形参表尾逗号触发 func_decl 动作 NULL 解引用

→ [返回索引](../issues.summary.md)

- [x] 修复 `func_decl` 两分支对 NULL proto 的解引用 —— **已修复（2026-12-28）**：`func_decl: func_proto_decl block` 与 `func_decl: func_proto_decl '=' value_expr semi` 补 `if ($$)` 防护；proto 为 NULL 时分别 `free_stmt_list($2)` / `expr_free($3)` 防泄漏，表达式体分支内层再补 `if ($3)`。复测 `func f(a int,) {}` / `func f(a int,) = 1;` 均报 `expected a valid function declaration.`（255），debug/release/asan 三构建一致
- [x] 补回归测试并三套全量回归 —— **已完成**：新增 `test/test-kl/test_syntax_null_guard.kl`（PROTO 前缀 ×2 锁定两种函数体形式）；三套回归 lit 各 738 过 / 4 unsupported / 0 失败、ctest 18/18/17，bison 零冲突

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

```koala
func f(a int,) {}
```

`koalac --cgen` 段错误（exit 139），仅输出 `expected an expr.` 后崩溃。表达式体形式同样崩溃：

```koala
func f(a int,) = 1;
```

</details>

<details>
<summary><b>🧭 根因（gdb 实证）</b></summary>

`func_proto_decl: FUNC ID error` 错误恢复产生式返回 `$$ = NULL`，而 `func_decl` 两个分支的动作直接解引用：

- `func_decl: func_proto_decl block` → `((FuncDeclStmt *)$$)->body = $2`（修复前 koala.y:1801）
- `func_decl: func_proto_decl '=' value_expr semi` → 同样无防护（修复前 koala.y:1810-1811）

gdb 确认崩溃点分别为上述两行。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [issue-27](../issue-27.md) 详情页原引用的 `#180` 为悬空编号（本地无 issue-180.md，当时 GitHub 最大编号 177），本 issue 即该崩溃的正式补号，issue-27 两处引用已改指本页。
- 尾逗号本身是否容忍是独立特性决策（见 issue-27），本 issue 只修崩溃。
- 同族 NULL 传播加固见 [gh-179](issue-gh-179.md)。
- GitHub: zhuguangxiang/koala-lang#178。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法</b></summary>

两个分支补 `if ($$)` 防护（与 issue-154/155 同款风格）；proto 为 NULL 时释放已解析的 body / 右值表达式防泄漏（`free_stmt_list` / `expr_free` 均 NULL-safe）。

</details>

<details>
<summary><b>🧪 测试</b></summary>

`test/test-kl/test_syntax_null_guard.kl`：`func bad_proto(a int,) {}` 与 `func bad_expr_body(a int,) = 1;`，PROTO 前缀两条连续 CHECK 要求各报一次 `expected a valid function declaration.`，崩溃即静默失败。

</details>
