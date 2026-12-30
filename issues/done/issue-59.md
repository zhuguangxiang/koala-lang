# 59. 运算符按操作数类型重载（`-` 同类相减）—— 编译器级，待讨论

← 返回 [问题列表](../issues.summary.md)

- [x] 已决策不放开（2026-12-30，by design）：`diff()` 为最终设计而非妥协，编译器与库均不改，按 wontfix 关闭

> 来源：`docs/Koala_TODO.md` §24

---

### 详细描述

<details>
<summary><b>🎯 诉求</b></summary>

Python 的 `datetime - datetime → timedelta` 与 `datetime - timedelta → datetime` 共用 `-` 运算符，靠操作数类型区分。

Koala 目前**不允许同名 dunder 运算符方法按参数类型重载** —— 写两个 `__sub__` 触发 `error: redefinition of '__sub__'`（实证于 `libs/koala/datetime/date.kl`、`datetime.kl`），`a - b` 只能绑**唯一一个**签名。

</details>

<details>
<summary><b>🔧 库侧现状（原记录为「妥协」，决策后确认为正式设计）</b></summary>

`-` 绑 `±Duration` 移位，两值求差为具名方法 `diff(o) -> Duration`；`Date` / `DateTime` 皆如此。

原记录认为这与 Python 心智不一致、`diff()` 是语言限制外溢；2026-12-30 决策确认：`diff()` 是正式 API，不是妥协。

</details>

---

### 修复方案

<details>
<summary><b>✅ 决策：不放开重载（2026-12-30）</b></summary>

结论：**不允许同名 dunder 运算符按参数类型重载**，现状即最终设计，按 wontfix 关闭。

- Koala 是静态类型语言：一个名字 = 一个签名，`a - b` 在编译期绑定唯一 `__sub__`，参数类型与返回类型编译期确定，没有运行期按类型分派的歧义。
- Python 式 `datetime - datetime` / `datetime - timedelta` 共用 `-`，把两种语义藏进同一个运算符，返回类型只能靠文档得知，与 Koala 的语义模型冲突，不采纳。
- 移位用 `-`（`date - duration`），求差用具名方法 `diff(o)`：语义不同的操作使用不同的名字。
- 原三个决策点全部落定：① 不放开重载；② 解析时机问题随之不存在；③ `diff()` 保留为唯一求差 API（不是别名）。

编译器、库代码、测试均不改动。

</details>