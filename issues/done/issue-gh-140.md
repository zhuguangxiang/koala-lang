# gh-140. `let x = }` 缺右值致解析器段错误（issue-154/155 同族新变体，单行/多行均触发）

→ [返回索引](../issues.summary.md)

- [x] 修复 `let`/`var` 带 `=` 但右值缺失、后接 `}` 时的 NULL 解引用段错误 —— **确认已修（2026-12-28 复测）**：本轮无需额外代码改动，issue-7 单行块改造与 issue-154/155 同族 NULL 防护已覆盖该变体；4 形态（let/var × 单行/多行）全部干净报 `expected an expr.` + `expected '}'.`（255），debug/release/asan 三构建一致
- [x] 补负向回归用例 —— **已完成**：`test/test-kl/test_syntax_null_guard.kl` 覆盖 4 变体（RHS 前缀 6 条连续 CHECK 计数锁定，崩溃即静默失败）；三套全量回归 lit 各 738 过 / 4 unsupported / 0 失败、ctest 18/18/17

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`let` / `var` 声明带 `=` 但右值表达式缺失、且后面紧跟 `}` 时，koalac 在语法动作里 NULL 解引用，直接段错误（exit 139），零诊断。**单行块与多行块均触发**（与 issue-155 仅限单行缺分号不同）。

2026-12-20 在 debug 全量构建（`build/debug/bin`）上确认，非旧安装版混载。

</details>

<details>
<summary><b>🧪 最小复现与边界对照（立案时 debug 实测）</b></summary>

```koala
func main() { let x = }
```

`koalac --cgen t.kl` → Segmentation fault (core dumped)，rc=139。

| 写法 | 立案时 | 2026-12-28 复测 |
|---|---|---|
| `func main() { let x = }` | ❌ SIGSEGV(139) | ✅ `expected an expr.` + `expected '}'.`(255) |
| `func main() { var x = }` | ❌ SIGSEGV(139) | ✅ 同上 |
| 多行块 `let x =` 后换行接 `}` | ❌ SIGSEGV(139) | ✅ 同上 |
| 多行块 `var x =` 后换行接 `}` | ❌ SIGSEGV(139) | ✅ 同上 |
| `func main() { let x =`（EOF 结尾） | ✅ `expected an expr.`(255) | ✅ 不变 |
| `func main() { let x = 1 }`（issue-155 已测） | ✅ syntax error(255) | ✅ 不变 |

</details>

<details>
<summary><b>🧭 根因初步分析</b></summary>

与已归档的 [issue-154](issue-154.md)/[issue-155](issue-155.md)（缺分号 → `var_set_where` NULL 解引用）同族的**新变体**：issue-155 防护的是 `local : var_decl semi / let_decl semi` 的 `$$` 为 NULL；本次 `=` 后表达式缺失，错误恢复产出的初始化表达式为 NULL。立案后 issue-7 的单行块改造与同族防护落地，2026-12-28 复测 4 形态均已走正常诊断路径，无需再补代码。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法（实际结论）</b></summary>

复测确认已被 issue-7 单行块改造 + issue-154/155 同族 NULL 防护覆盖，本轮未改代码；同批另修 `func_decl` / `case_body` / 元组赋值目标等 NULL 传播点，见 [gh-178](issue-gh-178.md)、[gh-179](issue-gh-179.md)。

</details>

<details>
<summary><b>🧪 新增测试</b></summary>

`test/test-kl/test_syntax_null_guard.kl`：`func let_rhs() { let x = }`、`func var_rhs() { var x = }` 单行变体 + `let_rhs_ml` / `var_rhs_ml` 多行变体；RHS 前缀 6 条连续 CHECK 锁定全部 `expected an expr.` 诊断数（含同文件其他崩溃点），任一点崩溃都会使计数不足而失败。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [issue-154](issue-154.md)、[issue-155](issue-155.md)：同族已修（缺分号变体）。
- [issue-126](../issue-126.md)：解析与诊断问题汇总（静默失败家族）。
- [gh-178](issue-gh-178.md)、[gh-179](issue-gh-179.md)：同批修复的其他 NULL 传播崩溃点。
- GitHub: zhuguangxiang/koala-lang#140。

</details>
