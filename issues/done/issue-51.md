# 51. 泛型复合赋值（`+=` / `-=` / `*=` / `/=` / `%=` 及位运算复合赋值）

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-31）—— 类型参数经 trait 约束解析运算符，降级为二元协议运算 + 赋值

> 来源：`docs/Koala_TODO.md` §3

---

### 详细描述

<details>
<summary><b>🔍 现状</b></summary>

`var s = a; s += b`（`T : Arithmetic`）报 `error: inplace assignment is not supported for 'T' type.`

</details>

<details>
<summary><b>🧠 根因</b></summary>

复合赋值在**泛型场景**没有走 `__iadd__` 等协议方法的下降路径（**具体类型上的复合赋值工作正常**）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 施工方向</b></summary>

泛型复合赋值下降为对应 `__i*__` 的协议调用，或降级为 `s = s + b` 的协议二元运算 + 赋值。

与 §1（VM handler 族）同步落地 —— §1 已于 2026-11-06 closed，阻塞已解除。

</details>

<details>
<summary><b>🛠 实际修法（2026-12-31）</b></summary>

采用降级方案：`parse_inplace_assign()` 接受 `SYM_TYPE_PARAM`，`get_operator_method()` 对类型参数改走 `get_func_from_tp()`（与 `parse_binary` 同源），从 trait 约束解析 `__i*__` / `__*__`。`Arithmetic` / `Bitwise` 只声明二元钩子，故走 `bin_exp` 回退（`s = s + b`），irgen 对泛型值发普通二元指令、运行期按 itable 分派。

- `get_func_from_tp()` 由 static 导出并在 `parser.h` 声明。
- 回归：`test/test-run/test_compound_assign_generic.kl`（int / float / 位运算）；无约束泛型仍报 `neither '__iadd__' nor '__add__' is defined`（`test_compound_assign_errors.kl`）。

</details>
