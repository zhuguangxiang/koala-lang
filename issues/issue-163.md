# 163. `&&` 组合条件中的 `x != nil` 不触发可空类型收窄

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [ ] 修复：`a && b` 为真的分支中，合并 `a`、`b` 各自的非空收窄结果（`while` 与 `if` 均适用）
- [ ] 新增回归测试：`test/test-run/` 覆盖 `while`/`if` × `x != nil && cond` / `cond && x != nil`，以及 `&&` 右侧使用左侧收窄结果
- [ ] 修复后，把 `test/test-run/test_gc_cms_outlive_main.kl` 中 `chain_sum` 的绕行写法恢复为 `while o != nil && k < limit`

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

单独的 `x != nil` 条件会把 `x` 从 `T?` 收窄为 `T`；一旦与其他条件用 `&&` 组合，收窄就失效，循环体或 `if` 分支中访问成员报错：

```text
a.kl:11:17: error: optional cannot use dot operator.
a.kl:12:13: error: optional cannot use dot operator.
```

10C.4 R3 编写 `test_gc_cms_outlive_main.kl` 的有界链表遍历时发现。

</details>

<details>

<summary>🧪 最小复现</summary>

```koala
class N {
    var v int
    var next N?
    func __init__(_v int) { v = _v; next = nil }
}

func f(h N?) int {
    var o = h
    var k = 0
    while o != nil && k < 3 {
        k = k + o.v
        o = o.next
    }
    return k
}

func main() { print(f(N(1))) }
```

预期：编译通过，输出 `1`。实际：第 11、12 行报 `optional cannot use dot operator.`，退出码 255。

</details>

<details>

<summary>📋 实测矩阵（Debug 构建）</summary>

| 写法 | 结果 |
|---|---|
| `while o != nil { o.v }` | ✅ 收窄（对 `o!.v` 还会提示 `!` 多余） |
| `if o != nil { o.v }` | ✅ 收窄，输出 `5` |
| `while o != nil && k < 3 { o.v }` | ❌ `optional cannot use dot operator.` |
| `while k < 3 && o != nil { o.v }` | ❌ 同上 |
| `if o != nil && k > 0 { o.v }` | ❌ 同上 |

</details>

<details>

<summary>🧭 影响</summary>

- 有界遍历、带守卫的可空访问等常见写法无法直接书写，只能拆成嵌套 `if` 或循环体内 `break`。
- 单条件与组合条件的行为不一致，容易让人误以为收窄规则只看表达式形状。
- 不影响运行时正确性，属于类型检查的易用性与一致性问题。

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案</summary>

1. 在类型检查器的条件收窄分析中，对 `a && b` 递归分析：真分支收窄集合 = `a` 的真分支收窄 ∪ `b` 的真分支收窄。
2. 分析 `b` 时已处于 `a` 为真的上下文，`b` 内部也应能使用 `a` 的收窄结果（如 `o != nil && o.v > 0`）。
3. `a || b` 的假分支可按对称规则处理（`!(a || b)` 等价于 `!a && !b`），可作为后续扩展，本条只要求 `&&`。
4. 收窄在循环体内遇到对变量的重新赋值时的失效规则保持与单条件一致。

</details>

<details>

<summary>🩹 临时绕行</summary>

循环条件只保留 `o != nil`，其余条件移入循环体：

```koala
while o != nil {
    if k >= limit {
        break
    }
    s = s + o.v
    o = o.next
    k = k + 1
}
```

</details>
