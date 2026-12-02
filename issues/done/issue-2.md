# 2. 没有内置 `assert`

← 返回 [问题列表](../issues.summary.md)

- [x] 非问题 —— 导入 `std/ut` 后使用 `ut.assert(condition)`；Koala 不内置未限定的 `assert`

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

脚本直接调用 `assert(cond)` 会报 `'assert' is not found`，因为 `assert` 不属于语言内置符号。

需要断言时，先导入 `std/ut`，再调用 `ut.assert(cond)`。这是标准测试工具的模块 API。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法</b></summary>

无需修复。内置断言并非当前语言约定；使用 `import "std/ut"` 后调用 `ut.assert(cond)` 即可。

</details>