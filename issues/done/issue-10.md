# 10. `ut.assert_eq` 传入可选类型时 koalac 断言崩溃

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-06，commit `beb8752d`）—— 断言改守卫，可选类型报干净类型错误而非崩溃
- [x] 回归：随修复入库 4 个用例；2026-12-29 在 `test_bound_symbolless_errors.kl` 补 `str?` 局部变量与 issue 原文逐字复现（`ut.assert_eq(dq.iter().next(), "v")`）
- [x] 复核（2026-12-29，koalac 0.579.0 build 614）：原场景报 `type argument 'str?' does not satisfy constraint on type parameter 'T'`；`next_strict()` 绕过写法编译运行正常；lit test-kl 184/184 通过

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`ut.assert_eq(dq.iter().next(), "v")`（`next()` 返回 `str?`）时 koalac 触发：

```
check_generic_bound: Assertion 'ts_sym && ts_sym->ts && ts_sym->ts->kind == TYPE_TYPE' failed
```

位置 `parser_expr.c:1847`。**应报类型错误，而不是断言崩溃。**

</details>

<details>
<summary><b>🩹 绕过办法</b></summary>

改用 `next_strict()`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 实际修法（commit `beb8752d`，2026-12-06）</b></summary>

`check_generic_bound`（src/parser/parser_expr.c）把
`ASSERT(ts_sym && ts_sym->ts && ts_sym->ts->kind == TYPE_TYPE)` 换成守卫判断：
符号存在且为 `TYPE_TYPE` 才调 `type_spec_compatible`；无类符号的类型（可选 `T?`、
`any`、元组、运行时 `as` 转换结果等）视为不满足约束，走正常 `kl_error` 报错路径
（`type argument '...' does not satisfy constraint on type parameter '...'`）；
数字内建类型仍可经 `number_base_satisfies_bound` 满足数字基类约束。

同提交附带 4 个回归测试：`test_bound_symbolless_errors.kl`、
`test_vararg_infer_error.kl`、`test_cast_any_unwrap.kl`、`test_generic_any_type_arg.kl`。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-12-06 commit `beb8752d` 修复断言崩溃（当时本详情页未同步）。

2026-12-29 复核确认已修复：逐字复现 issue 原场景报干净类型错误、回归测试通过；
在 `test_bound_symbolless_errors.kl` 补 `str?` 局部变量与 Deque 迭代器两个用例
（此前回归只覆盖 `int64?`/`any`）；归档并关闭 GitHub #10。

</details>