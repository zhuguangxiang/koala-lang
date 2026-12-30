# 20. `list[uint8]` 的整数字面量收窄规则前后不一致

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-30）：`check_valist_arg()` 补调 `parse_literal_as_expected()`（无需泛型守卫，与另三个调用点一致），构造器 / 字面量 / `append` 三路径统一按期望类型收窄、越界报 `overflows`；新增 2 个回归用例，lit 752 项（748 过 / 4 不支持 / 0 失败）+ C 18/18 + 全库测试 0 失败

---

### 详细描述

<details>
<summary><b>🔍 现象：三条路径两种结果</b></summary>

同样把 `int64` 字面量放进 `uint8` 元素位置：

| 写法 | 结果 |
|---|---|
| `var a = list[uint8](65, 66)` | ❌ `error: Incompatible type: expected 'uint8', but got 'int64'.`（每个实参各报一次） |
| `var b list[uint8] = [65, 66]` | ❌ `error: Types of two sides are not matched. lhs: list[uint8] =/= rhs: list[int64]`（列表字面量先自行推导成 `list[int64]`，再整体比对，不做逐元素收窄） |
| `var c list[uint8] = []; c.append(65)` | ✅ **编译通过且运行正确**（`T` 已绑定为 `uint8` 的方法调用反而接受了 `int64` 字面量） |

</details>

<details>
<summary><b>✅ 复测（2026-12-30）：三路径已修二</b></summary>

| 写法 | 结果 |
|---|---|
| `var b list[uint8] = [65, 66]` | ✅ 通过（字面量按期望元素类型逐元素收窄） |
| `c.append(65)` | ✅ 通过 |
| `c.append(256)` / `c.append(-1)` | ✅ 编译期报 `Value 256 overflows 'uint8' range` / `Value -1 overflows 'uint8' range` |
| `list[uint8](65, 66)` | ❌ 仍报 `Incompatible type: expected 'uint8', but got 'int64'.`（每个实参各一次） |
| `list[uint8](256)` | ❌ 报的是类型不匹配而非越界（同一根因） |

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```
func main() { var a = list[uint8](65, 66); print(a.len()) }
```

报错；把同一行换成下面则输出 `1`：

```
func main() { var c list[uint8] = []; c.append(65); print(c.len()) }
```

</details>

<details>
<summary><b>💥 影响</b></summary>

构造 `uint8` 序列（`frozenbytes(data Iterable[uint8])`、`Buffer`、`bytes.fill` 等入口）时，**最自然的两种写法都不可用**，只能写 `list[uint8](uint8(65), uint8(66))` 或先建空表再 `append`。

本轮 `test_frozenbytes.kl` 因此用 `byte_list(s str)` 辅助函数绕开。

</details>

<details>
<summary><b>🧠 初步分析</b></summary>

疑为三处的**类型检查入口不统一**：

- 泛型构造的变长实参走严格 `compatible` 检查；
- 列表字面量走「先推导整体类型再赋值兼容」；
- 已实例化泛型的方法实参走了**允许字面量收窄**的另一条路径。

需要定位后统一，而不是单独放宽某一处。

</details>

<details>
<summary><b>❓ 未定性</b></summary>

尚未判定 `append` 接受 `int64` 是「字面量收窄」的**有意设计**还是**漏检**（若存入的值超出 `uint8` 范围会怎样，**未测**）。

**已定性（2026-12-30）**：是有意设计的字面量收窄——`append(256)` / `append(-1)` 均在编译期报
`Value ... overflows 'uint8' range`（`narrow_lit_int()`，`parser_expr.c`），与 `let x uint8 = 256`
同一判定。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法</b></summary>

先确定**语言规则**（整数字面量能否隐式收窄到定长整型、在哪些位置），再让三处**共用同一判定**。

若允许收窄，则列表字面量应**按声明的元素类型推导**而非先推 `int64`。

**根因已定位（2026-12-30）**：变长实参检查 `check_valist_arg()`（`src/parser/parser_expr.c`）只调
`resolve_as_expected()`，漏调 `parse_literal_as_expected()`；固定形参的 `check_arg_type()` 与
关键字路径 `check_kw_arg()` 都调了，所以只有变长槽（构造器 `list[uint8](...)` 正是变长
`__init__`）不收窄。修法：在 `resolve_as_expected` 之后补调 `parse_literal_as_expected`，
收窄与越界报错复用 `narrow_lit_int()`，不新增判定逻辑，无需泛型守卫（见「修复落地」）。

</details>

<details>
<summary><b>🧪 建议测试</b></summary>

`test/test-ut/test_uint8_literal_narrowing.kl`，覆盖上述三条路径 + 越界字面量（`append(256)` / `append(-1)` / `list[uint8](256)`），锁定「哪些位置允许收窄、越界如何报错」。

</details>

<details>
<summary><b>✅ 修复落地（2026-12-30）</b></summary>

- 实现：`src/parser/parser_expr.c` 的 `check_valist_arg()` 在 `resolve_as_expected()` 之后补调 `parse_literal_as_expected(ps, e, expected)`，与 `check_arg_type()` / `check_kw_arg()` / `check_dfl_param()` 三处写法完全一致；收窄与越界复用 `narrow_lit_int()`，无新增判定逻辑。
- 不加泛型守卫：初版曾照搬 `parse_list()` 加 `!type_is_generic_var && !type_is_generic_ref` 判断，经核查后去掉。另三个调用点均无守卫；`parse_literal_as_expected()` 内部对 list（`list_elem_as_expected()`，592/613 行）与 dict（932 行）已有泛型守卫，标量与 tuple 走 `parser_visit_expr` 重解析后由泛型推断照常绑定 `T`。实测 `list(65,66)` / `list([1],[2])` / `list((1,2))` / `list([])` / `list({"x":1})` / `list(1.5,2)` 及 `func f[T](xs ...T)` 各形态，去守卫前后输出逐项相同。
- 回归用例：`test/test-run/test_valist_literal_narrow.kl`（构造器 / 字面量 / `append`、自定义 `...uint8` / `...int8`、显式转换与字面量混用、嵌套 `list[list[uint8]]([1,2],[3])`、`0xFF`、`list(65,66)` 推断不变）；`test/test-kl/test_valist_literal_overflow.kl`（构造器 `256` / `-1`、自定义变参 `300`、`append(256)` / `append(-1)`，五条越界诊断行号一致）。
- 验证：`./build-debug.sh` + `./install-debug.sh` + `./test-debug.sh`（lit 752 项：748 过 / 4 不支持 / 0 失败；C 18/18）+ `./build-std-koala-examples.sh`（全部测试通过，0 失败）。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-21 发现于 frozenbytes 独立类型实现的测试编写期间，已用辅助函数绕过，待讨论。

</details>