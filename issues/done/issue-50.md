# 泛型一元运算符协议分发（`__neg__` / `__bitnot__`）

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-30）—— 一元协议指令 `OP_NUM_NEG` / `OP_NUM_NOT` 端到端落地，泛型 / 用户类 / trait 值一元均可用

> 来源：`docs/Koala_TODO.md` §2

---

### 详细描述

<details>
<summary><b>🔍 现状</b></summary>

`-a`（`T : Arithmetic`）报 `error: unary '-' operator requires int or float type.`

`~a`（`T : BitwiseOperators`）报 `error: unary '~' operator requires int type.`

语义层**直接拒绝**泛型类型的一元运算。

</details>

<details>
<summary><b>🧠 根因</b></summary>

`OP_UNARY_*` 目前只是 **IR 层伪指令**，没有对应的协议下降路径与字节码族（对标二元的 `OP_NUM_*`，需要一元版本）。

</details>

---

### 修复方案

<details>
<summary><b>✅ 已完成（2026-12-30）</b></summary>

- [x] 语义层放开 trait 约束下的一元 `-` / `~`：`parse_unary` 新增 `find_unary_method` / `unary_protocol_ret`，镜像 `parse_binary` 按操作数符号类型分发（`SYM_TYPE_PARAM` → `get_func_from_tp`，`SYM_INSTANCE` → `get_instance_method`，`SYM_CLASS` → stbl），校验 0 参数，结果取 dunder 返回类型。仅当类型确实定义了 dunder 才走协议路径，否则保留原 `requires int or float type` 诊断。
- [x] 新增 `OP_NUM_NEG` / `OP_NUM_NOT`（`FORMAT_RxRx`，追加在 `OP_DYNAMIC_CAST` 后保持字节码编号稳定）。
- [x] isel：`isel_lower_unary_neg` / `isel_lower_unary_bit_not` 非 int/float 操作数回退到协议码；VM TARGET 经 `kl_call_neg` / `kl_call_bit_not`（`SLOT_NEG` / `SLOT_BIT_NOT`）按运行时类型分发，trait 值经 `kl_typeof`→`itab->tp` 落到具体类型槽位。
- [x] JIT：复用 `emit_slot3(..., nargs=1, SLOT_NEG/SLOT_BIT_NOT, ...)`，`@neg`/`@bnot` 实测编译出 `num.neg`/`num.not`（非回退）。
- [x] `emit_ir_unary` 末尾以 `exp->ts` 覆盖结果类型；`liveness.c` `unused_needs_reg()` 加入两个协议码。lvn/sccp/dce 已按操作数类型排除用户类（不编号、不折叠、保留副作用）。
- [x] 测试：`test/test-run/test_unary_protocol.kl`（A1 用户类 / A2 泛型约束 / A3 trait 值，解释器 + JIT），`test_dce_klass_op.kl` 扩展 unused `-e` → `print(-e)` 得 20。

</details>

<details>
<summary><b>🛠 施工方向（存档）</b></summary>

1. 语义层放开 trait 约束下的一元 `-` / `~`。
2. 新增一元协议指令与对应 `OP_NUM_NEG` / `OP_NUM_NOT`（或归入同一族）。
3. isel 与 VM handler 同步。

</details>

<details>
<summary><b>🔗 依赖关系</b></summary>

运行时部分依赖 §1（VM handler 族）—— 但 §1 已于 2026-11-06 全部 closed（16 条 TARGET 齐备），故本条的阻塞已解除。

</details>