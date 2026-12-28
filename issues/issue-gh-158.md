# gh-158. 单行 class 体分号分隔多字段致 var_set_where 空指针 SIGSEGV

← 返回 [问题索引](issues.summary.md)

- [x] 复现取证（2026-12-24，gh-157 步骤 0 验证时踩中）：最小复现 + gdb 栈定位 koala.y:2369
- [ ] 根因确认：`field_decl : var_decl semi` 动作中 `$$`（`$1`）为 NULL 的具体成因（疑错误恢复/ASI 同族，待定位）
- [ ] 修复：`var_set_where` 前判空 + 干净语法诊断（与 issue-154/155 修法同族）
- [ ] 回归测试：单行 class 多字段（分号分隔）用例进 lit，断言报错而非崩溃

---

### 详细描述

<details>
<summary>🐞 现象</summary>

单行 class 体内用 `;` 分隔两个字段声明，koalac 直接段错误（exit 139），零诊断，debug 构建必现，与优化选项无关（`--ssa` 单独也崩）：

```koala
class Point { var x int; var y int }
func main() {}
```

gdb 栈：

```
Program received signal SIGSEGV
yyparse (ps, scanner) at src/parser/koala.y:2369
2369        var_set_where($$, VAR_FIELD);
#1 new_parser_state ... parser.c:5466
#2 compile ... koalac.c:566
```

崩在 `field_decl : var_decl semi` 的语法动作：`$$ = $1` 为 NULL 时 `var_set_where($$, VAR_FIELD)` 无条件解引用。

对照不崩的形态：

- 单字段带尾分号 `class Point {\n    var x int;\n}` → 正常（exit 0）
- 多行、换行分隔字段 → 正常
- 函数体内分号分隔语句 `func main() { var a = 1; var b = 2; ... }` → 正常

</details>

<details>
<summary>🔬 最小复现</summary>

```koala
class Point { var x int; var y int }
func main() {}
```

`koalac min.kl --ssa` 必现 SIGSEGV（139）。

</details>

<details>
<summary>🧩 根因（初步）</summary>

`koala.y` `field_decl : var_decl semi / let_decl semi` 对 `$1` 未判空即调 `var_set_where`。单行第二个 `var` 前的分号/ASI 交互疑使 `var_decl` 归约产出 NULL（错误恢复路径），与已修的 [issue-155](done/issue-155.md)（local 缺分号 → `var_set_where` NULL）、在跟踪的 [gh-140](issue-gh-140.md)（`=` 后表达式缺失 NULL）同族，是 **class 字段 + 分号显式分隔**的新变体。具体哪个产生式在何种 lookahead 下产出 NULL 待 gdb 断点确认。

查重结论（2026-12-24）：无既有记录——[issue-154](done/issue-154.md)（已修）是**缺分号**变体，[gh-140](issue-gh-140.md) 是 `=` 后**表达式缺失**变体，[issue-116](issue-116.md) 是未初始化变量读取（`local` 规则另一处）；本条分号齐全仍崩，为新变体。另注意 [issue-163](issue-163.md) 的测试源码恰好引用了同形单行 class（`class P { var x int; var y int }`），按本条实测该写法必崩，其 dump 记录应源自多行版本。koala 解释器路径同样崩（`koala: 'koalac' killed by signal 11`）。

</details>

<details>
<summary>💥 影响</summary>

- 用户写单行 class（习惯 C/Java 分号风格）即编译器崩溃，无任何诊断。
- 同族缺口第三次出现（155、140、本条），提示 `field_decl`/`local` 动作对错误恢复 NULL 的防护不成体系。

</details>

---

### 修复方案

<details>
<summary>🛠️ 建议修复策略（待用户确认后实施）</summary>

- 镜像 issue-155 修法：`field_decl : var_decl semi / let_decl semi` 动作对 `$$` 判空，NULL 时走 `yyerror` 干净诊断（如「invalid field declaration」），不再解引用。
- 顺带排查 `field_decl` 其余产生式与 `prefix_field_decl` 的同类 NULL 缺口。
- 回归用例：单行 class 多字段分号分隔（本复现）+ 单字段尾分号（不回归）进 lit。
- 更彻底的方案（可选，另行讨论）：若语言 intend 支持分号分隔字段，应修语法使其合法而非仅报错——需求待拍板。

</details>