# 18. dict 字面量混用 bool 键与 int 键时断言崩溃

← 返回 [问题索引](../issues.summary.md)

- [x] 已修复 —— bool/int 键相等性补齐操作数类型守卫，双向不再崩溃（runtime 既有缺陷，与本轮 dict lowering 无关）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`{true: "a", 1: "b"}`（bool 键先存）触发：

```
object.h:596: to_raw_bool: Assertion '((v)->tag > (64 + 1))' failed
```

`{1: "a", true: "b"}`（int 键先存）同样崩溃，断言落在 `_get_raw_bits` 的 `ASSERT(is_intf(self))`。

进程 SIGABRT（**退出码 134**）。当前 debug 构建已复现，断言实际位于 `include/runtime/object.h:596`（旧记录的 519 为历史行号）。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```
func main() { print({true: "a", 1: "b"}) }
func main() { print({1: "a", true: "b"}) }
func main() { print({false: "a", 0: "b"}) }
```

</details>

<details>
<summary><b>📊 边界对照</b></summary>

修复后同一文件里（双向均不再崩溃，异类型键判不等、各自保留）：

| 字面量 | 修复前 | 修复后 |
|---|---|---|
| `{true: "a", 1: "b"}` | ❌ SIGABRT | ✅ `{true: a, 1: b}` |
| `{1: "a", true: "b"}` | ❌ SIGABRT | ✅ `{1: a, true: b}` |
| `{false: "a", 0: "b"}` | ❌ SIGABRT | ✅ `{false: a, 0: b}` |
| `{0: "a", false: "b"}` | ❌ SIGABRT | ✅ `{0: a, false: b}` |
| `{1: "a", 1.0: "b"}` | ✅ `{1: a, 1: b}` | ✅ 不变 |
| `{0.0: "a", -0.0: "b"}` | ✅ `{0: b}` | ✅ 不变 |
| `hashset[any]` 加 `true/1/false/0` | ❌ SIGABRT | ✅ 4 元素全 distinct |

</details>

<details>
<summary><b>🧠 根因（已确认）</b></summary>

`true.hash() == (1).hash()`、`false.hash() == (0).hash()`（实测同值），故 bool 键与对应 int 键必然哈希碰撞，进入 `_dict_key_eq_`（`src/objects/dictobj.c:17`）/`_hashset_entry_eq_`（`src/objects/hashset.c:31`）的相等性判断。

两者的同类型快速分支（`is_int&&is_int`、`is_bool&&is_bool` 等）对 bool+int 都不匹配，落到 `kl_call_eq`，按**左操作数**类型分发：

- bool 先存 → `_bool_eq`（`boolobj.c`）对 int 操作数无校验直接 `to_raw_bool` → `ASSERT(is_intf(v))` 失败；
- int 先存 → `_int_eq`（`intobj.c`）对 bool 操作数无校验直接 `_get_raw_bits` → 同样断言失败。

语言层 `==` 严格同类型（`true == 1`、`false == 0` 均为**编译错误**），跨类型相等只在 runtime 容器键比较中出现。是**类型判别缺失**，而非断言过严。

</details>

<details>
<summary><b>✅ 定性结论</b></summary>

**runtime 既有缺陷，与本轮 dict lowering 改动无关。** 跨类型 `==` 在前端即编译错误，唯一可达路径是容器键相等性（`kl_call_eq`），该路径不经过 lowering；单键 `{true: 1}`/`{1: true}` 一直正常，仅同哈希异类型键碰撞才触发。无需改动前二进制对照即可定性。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修复实施</b></summary>

在 primitive 的 `__eq__`/`__ne__` 入口对**右操作数**补类型守卫，非匹配类型时 eq 返回 `false`、ne 返回 `true`（与语言层「跨类型不等」一致），断言保持不动：

- `src/objects/boolobj.c`：新增 `_bool_operand`（直 bool 或 intf 包装 bool，`itab->tp == &bool_type`），`_bool_eq`/`_bool_ne` 先校验再 `to_raw_bool`。
- `src/objects/intobj.c`：新增 `_int_operand`（直 int/uint 或 intf 包装 int/uint），`_int_eq`/`_int_ne` 先校验再 `_get_raw_bits`；保留 int/uint 既有按位比较语义。

一处修两方法即覆盖 dict、hashset 与泛型 `Equatable` 路径（均经 `kl_call_eq` 分发到这两个方法）。float 跨类型哈希不碰撞、容器路径不可达，不在本次范围。

⚠️ 未放宽任何断言。

</details>

<details>
<summary><b>🧪 回归测试</b></summary>

新增 `test/test-run/test_dict_bool_int_key.kl`（普通 + `KOALA_JIT=0` 两条 RUN）：覆盖 bool/int 双向键、`false/0` 双向、单键 `{true: 1}`/`{1: true}`、int/float 与 ±0.0 边界、`hashset[any]` 混用，锁定输出与「异类型键各自保留、不合并」。

全量回归：

| 构建 | lit | C 单测 |
|---|---|---|
| debug | 724/724 | 16/16 |
| release | 724/724 | 16/16 |
| asan | 724/724 | 15/15 |

release 无 `different signedness` 警告。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-21 发现于 Phase 3 收尾核对 `klr_const_map` 语义期间，用户确认先记录、待后续处理。

2026-12-20 确认复现、定性为 runtime 既有缺陷并修复（bool/int 操作数类型守卫），新增回归测试，三构建全量回归通过。

</details>