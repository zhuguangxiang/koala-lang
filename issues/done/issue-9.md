# 9. 误写 `p.0` 访问元组元素时，koalac 段错误

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复 —— `p.0` 现在产生编译诊断，不再导致 `koalac` 段错误

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

元组下标应写 `p[0]`；误写成 `p.0` 时 `koalac` 直接 **Segmentation fault**，`koala` 只打印 `koala: compilation failed`。

应给出语法/类型错误提示，而不是崩掉。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```
for p in [("x", "y")] { print(p.0) }
```

元素类型无关，`let t (int8, int) = (3, 1); print(t.0)` 同样崩。崩溃点在 `parser_expr.c` 的 `count_positional_args`（`check_call_args` → `parse_call` 路径）。

回归测试：`test/test-kl/test_tuple_dot_index_error.kl`。已用当前 `koalac` 确认该用例输出编译错误并以非零状态退出；测试已取消 XFAIL。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法</b></summary>

（原记录未给出方案，待补充。目标是把段错误换成正常的语法/类型错误诊断。）

</details>