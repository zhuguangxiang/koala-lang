# gh-172. -O1 const_copy_prop 重复打印同一常量错误诊断（溢出可达 3 次/死块 2 次，-O2 各 1 次）

← 返回 [问题列表](issues.summary.md)

- [ ] 待修：-O1 同一常量错误重复打印（可达 3 次 / 死块 2 次），-O2 各 1 次；存在性/位置已对齐（gh-166 项 6），仅次数差异；建议按位置 + 种类去重

### 详细描述

---

<details>
<summary>📋 现象</summary>

-O1（`const_copy_prop`）对同一个常量错误**重复打印多次**诊断，-O2（SCCP）只打印一次。
gh-166 项 6（死分支诊断口径对齐，方向 A）完成后，两侧诊断的**存在性与位置已完全对齐**，仅**次数**不同。

实测（debug）：

| 形状 | -O1 次数 | -O2 次数 |
|---|---|---|
| 可达溢出 `let a = 9223372036854775807; print(a + 1)` | 3 | 1 |
| 死块溢出（同语句置于 `if false {}`） | 2 | 1 |

诊断文案均为 `signed integer overflow in binary add`，位置相同。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
func main() {
    let a = 9223372036854775807
    print(a + 1)
}
```

- `koalac x.kl --opt`：打印 3 次 overflow 错误
- `koalac x.kl --ssa`：打印 1 次

死块形状（`if false { let a = ...; print(a + 1) }`）：-O1 打印 2 次，-O2 打印 1 次。

</details>

---

<details>
<summary>🔍 根因初步</summary>

`const_copy_prop` 的多轮/多处传播路径对同一指令重复触发诊断，缺少按
`(file:line:col + 诊断种类)` 的去重；SCCP 侧诊断天然每指令一次。

</details>

### 修复方案

---

<details>
<summary>🔧 建议</summary>

-O1 诊断按位置 + 种类去重（或记录已诊断指令集合），与 -O2 对齐为每处一次。
属**诊断质量**缺陷，非正确性问题；与 gh-166 项 6 正交，项 6 不修此项。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](done/issue-gh-166.md) 项 6（死分支诊断口径对齐，方向 A）完成后发现此次数差异；
  项 6 只对齐存在性/位置，本项单独跟踪。

</details>