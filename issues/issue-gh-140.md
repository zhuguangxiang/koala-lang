# gh-140. `let x = }` 缺右值致解析器段错误（issue-154/155 同族新变体，单行/多行均触发）

← 返回 [问题索引](issues.summary.md)

- [ ] 未修复：`let`/`var` 带 `=` 但右值缺失、后接 `}` 时 koalac NULL 解引用段错误（exit 139），零诊断
- [ ] 待补测试：`let x = }` / `var x = }`（单行 + 多行）负向用例，应报语法诊断且非崩溃退出

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`let` / `var` 声明带 `=` 但右值表达式缺失、且后面紧跟 `}` 时，koalac 在语法动作里 NULL 解引用，直接段错误（exit 139），零诊断。**单行块与多行块均触发**（与 issue-155 仅限单行缺分号不同）。

2026-12-20 在 debug 全量构建（`build/debug/bin`）上确认，非旧安装版混载。

</details>

<details>
<summary>🧪 最小复现与边界对照（debug 实测）</summary>

```koala
func main() { let x = }
```

`koalac --cgen t.kl` → Segmentation fault (core dumped)，rc=139。

| 写法 | 结果 |
|---|---|
| `func main() { let x = }` | ❌ SIGSEGV(139) |
| `func main() { var x = }` | ❌ SIGSEGV(139) |
| 多行块 `let x =` 后换行接 `}` | ❌ SIGSEGV(139) |
| `func main() { let x =`（EOF 结尾） | ✅ `expected an expr.`(255) |
| `func main() { let x = 1 }`（issue-155 已测） | ✅ syntax error(255) |

</details>

<details>
<summary>🧭 根因初步分析</summary>

与已归档的 [issue-154](done/issue-154.md)/[issue-155](done/issue-155.md)（缺分号 → `var_set_where` NULL 解引用）同族的**新变体**：issue-155 防护的是 `local : var_decl semi / let_decl semi` 的 `$$` 为 NULL；本次 `=` 后表达式缺失，错误恢复产出的初始化表达式为 NULL，疑似 `let_decl` / `var_decl` 动作中另一处对 NULL 解引用（具体动作待 gdb/ASan 栈定位）。EOF 形态走正常诊断路径，不崩溃。

</details>

---

### 修复方案

<details>
<summary>🛠 建议修法</summary>

debug/ASan 版 koalac 取崩溃栈定位 `koala.y` 具体动作，按 issue-154/155 同款补 NULL 防护；可选增强：相关宏自身 NULL-safe。

</details>

<details>
<summary>🧪 建议新增测试</summary>

并入 `test/test-kl/test_missing_semi.kl` 或新建负向用例：`let x = }` / `var x = }`（单行 + 多行）应报语法诊断且非崩溃退出（lit ShTest pipefail 下 `!` 要求非零退出 + filecheck 命中诊断）。

</details>

<details>
<summary>🔗 关联</summary>

- [issue-154](done/issue-154.md)、[issue-155](done/issue-155.md)：同族已修（缺分号变体）。
- [issue-126](issue-126.md)：解析与诊断问题汇总（静默失败家族）。
- GitHub: zhuguangxiang/koala-lang#140。

</details>