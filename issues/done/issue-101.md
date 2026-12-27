# 数值类型字符串解析 API（from_str 家族）

← 返回 [问题列表](../issues.summary.md)

- [x] 已完成 —— 以 str 实例方法落地：`to_int`/`to_int_or` 加 `base`，新增 `try_to_int`/`try_to_float`；from_str 静态家族被取代

> 来源：`docs/Koala_TODO.md` §14（2026-09-12 建立）
>
> 设计定案见 `Koala_Design_Overview.md` §5.2 / §6。

---

### 详细描述

<details>
<summary><b>🔍 现状（源码核实）</b></summary>

- `int64.__init__(x int64 | uint64 | float64 | str, base = 10)`、`uint64` 同形、`float64.__init__(x int64 | uint64 | float64 | str)` —— 三个主类型构造器 union **仍含 `str`**。
- `intobj.c` 中 `int_init` / `str_to_int` 整段被注释（lines 48-119）—— 构造器路径上的 str 解析**未实现**，`int64("100")` 当前命中 not_impl。
- `str.to_int` / `to_int_or` / `to_float` / `to_float_or` 在 `strobj.c` 中是活的（`_str_to_int` 等，调用 `str_to_int` helper）—— `_or` 家族的既有先例。
- 窄类型（int8/16/32、uint8/16/32、float16/32）的 `__init__` 已是纯数值 union（`@intrinsic`），无需改动。
- src 中**不存在任何 `from_str`**。

</details>

<details>
<summary><b>📝 后续变更</b></summary>

**Update (2026-10-31)**：`str` 与 `base` 已从 `int64` / `uint64` 构造器移除（`number.kl`）；`int("12")` / `int64("ff", base = 16)` 现在是**调用点的类型错误**，而不再是 `emit_int_call()` 的 NYI abort，且 `emit_int_call()` 只做数值 cast。

`float64.__init__` 保留了 `str`，因为 `float64("inf")` / `"nan"` / `"3.14"` 字符串字面量在编译期折叠（今天唯一能写 inf / nan 的方式，见 §20 / §22）；运行期的 str 已报 "use 'to_float()'"。

**已解决（2026-12-27）**：base 解析与 `try_` 形态改由 **str 实例方法**交付——`str.to_int(base=10)` / `str.to_int_or(default, base=10)`（base 2–36，非法 base panic）、`str.try_to_int(base=10) int?` / `str.try_to_float() float64?`（失败返 nil）。原 number 类型上的 `from_str_or` / `try_from_str` 静态家族被此方案取代，不再实施。

</details>

<details>
<summary><b>🎯 目标形状</b></summary>

> 注（2026-12-27）：此静态家族形态**最终未采用**，改用 str 实例方法（见「实现清单」）。以下为原始设计存档。

每个主数值类（int64 / uint64 / float64）：

```koala
@native
pub func __init__(x int64 | uint64 | float64) {}              // 去掉 str，纯数值 union → cast op

@native
pub static func from_str_or(s str, fallback int64, base = 10) int64 {}

@native
pub static func try_from_str(s str, base = 10) int64? {}
```

- `from_str_or`：**主形态**，裸返回可内联算术；fallback 必传无隐式默认（nothing hidden）。
- `try_from_str`：**检测形态**，`T?` + narrowing。
- 无裸 `from_str`；`base ∉ [2,36]` → panic（bug 类）。
- float64 无 base：`from_str_or(s, fallback) float64` / `try_from_str(s) float64?`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 实现清单（最终落地）</b></summary>

最终采用 **str 实例方法**交付解析能力，而非 number 类型上的 from_str 静态家族：

- [x] `str.to_int(base=10)` / `str.to_int_or(default, base=10)`：base 2–36，`0x` 前缀按 16 进制接受，非法 base panic（`strobj.c` `_check_base`，Linux 0/-1 错误约定）。
- [x] 新增 `str.try_to_int(base=10) int?` / `str.try_to_float() float64?`：解析失败返 nil，供 `if let` 窄化。
- [x] `str_to_int(buf, len, base, ok)` 加 base 参数（`strtoll`），保留严格全消费 + ERANGE 溢出检查（`src/common/str.c` / `include/common/str.h`）。
- [x] `libs/std/builtin/str.kl` 四个方法声明 + doc comment。
- [x] `intobj.c` 注释掉的 `int_init` / `str_to_int` 死代码已删除。
- [x] 测试：`test-run/test_str_to_int_base.kl`、`test-run/test_str_to_int_base_panic.kl`（各 base、fallback、try_ narrowing、base 非法 panic）。
- [x] 原 `from_str_or` / `try_from_str` 静态家族：被 str 实例方案取代，不再实施（解析能力已由 str 方法覆盖）。

</details>

<details>
<summary><b>🔗 与既有 API 的关系</b></summary>

- `str.to_int` / `to_int_or` / `to_float` / `to_float_or`：本 issue 即为 `to_int` / `to_int_or` 加 `base`、新增 `try_to_int` / `try_to_float`，str 实例方法即最终形态；`to_float` / `to_float_or` 维持不变。
- `int64.to_float()` / `float64.to_int()`（§13.6 NYI 1b/2b）：数值→数值，与 from_str（str→数值）正交，各自独立验证。

</details>

<details>
<summary><b>📚 设计依据</b></summary>

- minimize-panic 原则（`Koala_Design_Overview.md` §6）。
- 显式回退解决安全 vs 易用（§5.2）：fallback 必传 = 失败决策写在调用点 = nothing hidden。
- 模式演化：panic+`_or`（旧）→ `_or`+`try_`（新）。

</details>