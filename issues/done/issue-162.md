# 162. `str!` 被推断为 `Sequence[str]`；`int(str)` 不支持，应用 `.to_int()`

← 返回 [问题索引](../issues.summary.md)

**状态清单**

- [x] 确认 dict 下标结果为 `str` 正常（`test2.kl` 验证）；`int()` 不接受 `str`，转整数用 `.to_int()`
- [x] 确定语义：不是问题。对非可选 `str` 使用 `!` 后报错属合理行为，不修改
- [x] 类型检查不修改（随上一条结论）
- [x] lit 测试：`test/test-run/test_gc_cms_class.kl` 已改为 `stats["cms_cycles"].to_int()` 并判断 `> 0`，5 条 RUN 均通过
- [x] dict 下标与 `nil` 比较：不是问题。`__getitem__` 是 `[]` 的实现，键不存在时抛异常，返回非可选 `V` 合理

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

在 10B 中为 `test_gc_cms_class.kl` 增加 CMS 正向断言时发现（2026-12-15，debug 构建）。

| 写法 | 结果 |
|---|---|
| `print(gc.get_stats()["cms_cycles"])`（`test2.kl`） | 正常，打印 `0` |
| `int(gc.get_stats()["cms_cycles"])` | `Incompatible type: expected 'int64 \| uint64 \| float64', but got 'str'`（`int()` 不接受 `str`，属设计如此） |
| `gc.get_stats()["cms_cycles"].to_int() + 1` | 正常，打印 `1`（推荐写法） |
| `int(gc.get_stats()["cms_cycles"]!)` | `... but got 'std/builtin.Sequence[str]'`（`!` 推断问题） |
| `let v = gc.get_stats()["cms_cycles"]!; print(v)` | 编译通过，打印 `0` |
| `let s = "ab"; print(s! == "ab")` | `operator '==' is not defined in type 'Sequence[str]'` |
| `let v = 3; print(v! == 3)` | `only optional type/Sequence's subtype can use bang operator` |
| `let s = gc.get_stats(); let v = s["cms_cycles"]; print(v != nil)` | `cannot compare non-optional type with optional type for '!=' operator` |
| `let s = gc.get_stats(); let v = s["cms_cycles"]; v != "0"` | 正常 |

</details>

<details>

<summary>🧭 初步分析</summary>

- `libs/std/builtin/dict.kl:35` 定义 `__getitem__(key K) V`，下标结果是非可选的 `str`。因此和 `nil` 比较时报错符合当前设计，只是提示不够直观。
- 真正的问题在于 `!`：`str` 是 `Sequence` 的子类型，`!` 对 Sequence 子类型合法，但结果类型被推断成 `Sequence[str]`，丢失了 `str`。之后 `==` 和 `int(...)` 都会失败；只有 `print` 这类不依赖具体类型的用法能通过。
- 同一段代码先赋值给变量再加 `!`，结果也一样，说明问题和“函数返回值直接取下标”无关。

</details>

<details>

<summary>🧪 最小复现</summary>

```bash
koala -e 'let s = "ab"; print(s! == "ab")'
koala -e 'import "std/gc"; print(int(gc.get_stats()["cms_cycles"]!))'
```

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案（已定：不修复）</summary>

结论（2026-12-16）：`str!` 报错、dict 下标与 `nil` 比较报错均属合理行为；`__getitem__` 键不存在时抛异常。转整数用 `.to_int()`，测试已同步修改。以下为原讨论记录：

1. 对 Sequence 子类型使用 `!` 时保留原类型（`str!` 推断为 `str`）；或者与 `int` 一致，直接报错，禁止对非可选值使用 `!`。
2. dict 下标与 `nil` 比较时，在报错中提示 `__getitem__` 返回非可选的 `V`，查找可能不存在的键应改用 `get`。
3. 新增 lit 测试，覆盖上表各写法的期望结果。

</details>
