# 165. `kl_call_intf()` 未预留调用者出参区，被调帧覆盖调用者参数

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [ ] 评估：与 issue 161 一起核实“仅被 C 副本引用”的风险
- [ ] 回归用例：新增覆盖该调用约定的 C 白盒用例
- [ ] 修复并验证

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

`include/runtime/abstract.h` 中 `kl_call_intf()` 调用前不像 `kl_call_slot()` 那样执行 `_incr_stack_top(ks)` / `_decr_stack_top(ks)`。issue 164 现场中，`write_str` 被调帧 locals 从下标 8 开始，覆盖了 `do_print`（`src/modules/builtin.c`）的 4 个出参。`do_print` 已将参数拷入 C 局部变量，本次未出错，但这些对象此时只被 C 局部变量引用，GC 不可见。

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案</summary>

让 `kl_call_intf()` 与 `kl_call_slot()` 一致，在 `ks->cf` 存在时调用前后调整栈顶；与 issue 161 一并评估、单独验证，不混入 issue 164 的修复。

</details>
