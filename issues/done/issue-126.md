# 解析与诊断问题：空 case 臂 EOF 无行号、case is 换行体须花括号、裸 var 静默失败、方法链断行

→ [返回索引](../issues.summary.md)

- [x] 全部结案（2026-12-28）：第 1 项已修（空臂定向诊断），第 2 项设计如此（多语句须花括号，回退误改），第 3 项确认已被近期诊断加固顺带修复，第 4 项设计如此不修

> 来源：plot 兼容性运动（colorbar/subplots/tight_layout）期间实测；部分现象与更早会话的「静默解析失败」记录同族

---

### 详细描述

<details>
<summary><b>1️⃣ 空 `case _:` 臂（无语句）→ `unexpected end of file.`，无行列号，exit 255</b></summary>

```kl
func main() {
    let x = 2
    switch x {
    case 1: { print("one") }
    case _:
    }
}
```

```text
p3_case_empty.kl: error: unexpected end of file.
koala: compilation failed
```

exit 255。给 default 臂加任意语句即编译通过。规避：default 臂必须有语句，或整臂删除（仅 `case is` 的 switch 合法）。同族见 [#7](issue-7.md)（单行块里 `let` 解析失败，同款 EOF 无行号）。注：#7 的诊断质量修复（2026-12-28）后，本条兜底报错已带行列且不再误报 EOF（实测指向 `case _:` 后的 `}` 处 `5:5`，文案 `syntax error.`）；空臂被拒本身仍开。

**已修（2026-12-28）**：`case_clause` 增 `CASE case_pattern_list ':' error` 产生式，空臂报 `expected a statement in case body.` 并指向空臂后的 `}` / 下一 `case` 处（行列齐全），不再泛化 `syntax error.`；空臂仍按设计拒绝（须有语句）。回归 `test/test-kl/test_case_body_errors.kl`。

</details>

<details>
<summary><b>2️⃣ 泛型 `case is list[T]:` 多语句换行体 → `expected 'case' in switch body.`</b></summary>

```kl
func main() {
    var v any = [1, 2]
    switch v {
    case is list[int]:
        print("list")
        print("again")
    case _: { print("other") }
    }
}
```

```text
p4b_case_is.kl:3:14: error: expected 'case' in switch body.
```

多语句体**必须花括号**（`case is list[T]: { ... }` 通过）。探针实测边界：单语句换行体通过；同行单语句体（`case is list[T]: return x`）通过；普通类的 `case is A:` 换行体通过 —— 只有「泛型 + 多语句换行体」报错。

**设计裁定（2026-12-28）：不是问题，多语句体必须花括号**——复测更正原边界：「无花括号多语句换行体」对**所有**臂（值 / 普通类 / 泛型）一律拒绝，并非仅泛型（原记录「普通类换行体通过」实为单语句体），行为本就统一且符合「多语句须花括号」设计。曾一度将 `case_body` 扩为 `local_list` 统一接受多语句换行体，经用户裁定方向相反，已**回退**该接受改动，恢复原语法（`case_body` 单语句或 block、`case_tail` 含 semi），bison 零冲突、零警告。无花括号多语句体仍报既有 `expected 'case' in switch body.`（文案误导，列为可选改进项）。回归 `test/test-run/test_case_body_multistmt.kl`（花括号多语句可用）/ `test/test-kl/test_case_body_errors.kl`（无花括号拒绝）。

</details>

<details>
<summary><b>3️⃣ 函数体内无类型无初值的 `var y` / `let y` → 完全静默失败</b></summary>

```kl
func main() {
    var y
    print("a")
}
```

```text
koala: compilation failed
```

exit 255，**零诊断**（连错误行都没有）。`let y` 同形同静默；与声明位置无关（块中/块末都静默）。对照：顶层裸 `var y` 有正常诊断 `1:5: error: expected a type or '='.`。

**已修（2026-12-28 确认）**：近期诊断加固（gh-178 / gh-180 NULL 守卫族）已顺带消除静默失败——函数体裸 `var y` 现报 `2:9: expected a type or '='.`，裸 `let z` 报 `expected type or '='.`（let / var 文案冠词差异为既有），与顶层一致。回归 `test/test-kl/test_case_body_errors.kl` 钉住。

</details>

<details>
<summary><b>4️⃣ 方法链跨行断行 → 误导性连锁错误</b></summary>

```kl
func main() {
    let s = "abc"
    let n = s
        .len()
    print(n)
}
```

```text
p14_chain.kl:4:9: error: expected '}'.
p14_chain.kl:4:10: error: too few arguments in function call.
p14_chain.kl:5:11: error: 'n' is not found
```

换行处被 ASI 断成两条语句，报错位置与真实原因（不支持换行续链）脱节。同族见 [#27](issue-27.md)（右括号前换行被 ASI 插分号）。规避：链保持一行，或先绑中间局部。

**设计裁定（2026-12-28）：不是问题，不修**——ASI 不支持行首 `.` 续链属设计如此，链保持一行或先绑中间局部即可；连锁报错虽误导但行为本身符合设计。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方向</b></summary>

- 第 1 项：`case_clause` 增空臂 error 产生式，定向报 `expected a statement in case body.`（已实施）。
- 第 2 项：设计如此——多语句体必须花括号；原统一拒绝行为正确，回退一度误改的「接受多语句换行体」逻辑（`case_body` / `case_tail` 还原），bison 零冲突零警告。
- 第 3 项：函数体裸声明诊断已由近期 NULL 守卫加固顺带修复，确认并加测试钉住（已完成）。
- 第 4 项：用户裁定不是问题（设计如此），不修。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#7](issue-7.md)：单行块 `let` 解析失败（EOF 无行号，第 1 项同族）。
- [#27](issue-27.md)：ASI 断行问题（第 4 项同族）。
- [#111](../issue-111.md) / [#112](../issue-112.md)：switch/case 路线图（第 1、2 项所在功能面）。

</details>

<details>
<summary><b>📅 记录状态</b></summary>

2026-11-22 以 koala 0.459（build 505）探针复现 4 项。

2026-12-28 修复第 1 项（空臂定向诊断），确认第 3 项已被近期诊断加固顺带修复；第 2 项经用户裁定「多语句体必须花括号」（设计如此），回退一度误改的接受逻辑、恢复原语法；第 4 项经用户裁定「不是问题」。新增 `test_case_body_multistmt.kl`（花括号多语句可用）/ `test_case_body_errors.kl`（无花括号拒绝 + 空臂 + 裸 var/let）；构建加 bison `-Wall -Werror` 强制零警告；三套全量回归 741/4/0、ctest 18/18/17 全绿，本条全部结案归档。

</details>
