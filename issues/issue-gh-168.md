# gh-168. float `%` 常量折叠与运行时结果不一致（-5.0 % -3.0 折叠得 -5，运行时得 -2）

← 返回 [问题列表](issues.summary.md)

- [ ] 暂不修：不在 gh-166/gh-167 对齐范围内，只登记备查（2026-12-27 裁定：编译期保持对齐 `-O1`，折叠侧不动，分裂由本单跟踪）
- [ ] 待议：float `%` 负数语义（折叠侧 Python 式调整 vs 运行时 fmod），四处实现需统一
- [ ] 回归：语义定案后补对拍用例

### 详细描述

---

<details>
<summary>📋 现象</summary>

float 取模在常量折叠时带负数调整（`if (res < 0) res += y`），运行时是纯 `fmod`，同一表达式结果不同。

gh-166 项 2 对齐后：`-O1`（`const_copy_prop`）与 `-O2`（SCCP）的常量折叠结果**已一致**，
分歧只在「编译期折叠 vs 运行时」——`-5.0 % -3.0` 折叠得 `-5`，运行时得 `-2`。
该事实不在 gh-166/gh-167 对齐范围内，单独登记、暂不修。

| 表达式 | 运行时 | 常量折叠（-O1 / -O2 已一致） |
|---|---|---|
| `-5.0 % -3.0` | -2 | -5 |
| `-5.0 % 3.0` | -2 | 1 |
| `5.0 % -3.0` | 2 | 2 |

整数 `%` 无此问题（C 语义截断取模）。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
func m(a float, b float) float { return a % b }
func main() {
    print(m(-5.0, -3.0), m(5.0, -3.0), m(-5.0, 3.0))
}
```

- `koala x.kl`（默认 -O1，内联后折叠）输出 `-5 2 1`
- `koala x.kl ++ --no-inline`（运行时 fmod）输出 `-2 2 -2`

</details>

---

<details>
<summary>🔍 根因</summary>

折叠侧三处均做 Python 式调整（2026-12-27 逐处核实）：`src/klr/opt/const_copy_prop.c:472-473`、
`src/klr/ssa/sccp_fold.c:345-346`（gh-166 项 2 为对齐 -O1 补上）、`src/parser/parser_expr.c:4507-4508`。
运行时两处均纯 `fmod`：解释器 `_float_mod`（`src/objects/floatobj.c:220`）、JIT `emit_float_mod`
（`src/jit/jit.c:1142-1153`，直接调用 libc `fmod`）。

</details>

### 修复方案

---

<details>
<summary>🔧 待议</summary>

先定语义再统一四处：

- 方案 A（截断取模，对齐运行时）：删掉三处 `if (res < 0) res += y`，全部用 `fmod`；
- 方案 B（Python 向下取模）：改运行时两处（并考虑整数 `%` 是否一起改为 Python 语义）。

本单只做记录，暂不修（gh-166 项 2 按「严格对齐 const_copy_prop」已保留折叠侧行为，
-O2 与 -O1 折叠结果一致）。

> 2026-12-27 用户裁定：编译期**保持对齐 `-O1`**，折叠侧三处不动；编译期与运行时的分裂由本单
> 跟踪，语义定案后再统一五处。gh-167 收口 review 据此确认 `sccp_fold.c` 现状不改（该文件头部
> 「折叠须复现运行时」的总原则，在 `%` 这一处是本单记录的既有例外，代码内已注明 gh-168）。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](done/issue-gh-166.md)：项 2 对齐 `const_copy_prop` 时发现本分裂。

</details>
