# 161. `kl_call_cmp` 用 C 局部数组传参给原生 slot，参数副本不在 GC 根中（待确认，可能不是问题）

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [ ] 确认：逐个检查 `kl_call_cmp` / `kl_call_slot` 调用点，看是否存在“对象只被 C 局部参数数组引用”的情况
- [ ] 若确认存在：补 C 单元测试（原生 slot 内触发 GC，参数对象必须存活）并决定修复方式
- [ ] 若确认不存在：记录结论，按“非问题”归档

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

`include/runtime/abstract.h` 中 `kl_call_cmp()` 构造 `TValue args[] = { *a, *b }`（C 栈局部数组）后调用 `kl_call_slot()`。`kl_call_slot()` 在有 `ks->cf` 时把 `stack_top` 加上调用方的 `max_call_args`，被调函数若是 koala 代码，`kl_call_code()` 会把参数 `memcpy` 进新帧 locals；若是原生函数，`kl_call_cfunc()` 直接把 C 数组指针交给原生实现，这份副本不在 VM 栈、ShadowStack 等任何根中。10A.4 审计发现。

</details>

<details>

<summary>🧭 为什么可能不是问题</summary>

- `stack_top` 已加上 `max_call_args`，调用方帧的寄存器与参数区都在扫描范围内，原生 slot 内部新压的帧不会覆盖它们。
- `a`、`b` 一般指向调用方 VM 寄存器或容器中的元素，副本引用的对象仍可经原位置到达；只要原位置在回调期间不被改写，对象就存活。
- 只有“对象仅被这份 C 副本引用”（例如调用方刚构造、未写入 VM 栈的临时值，或回调期间原位置被重入修改）时才会出现悬空引用。是否存在这类调用点尚未核实。

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案（仅在确认是问题后实施）</summary>

1. 在 `kl_call_slot()` 中，有 `ks->cf` 时把 `args` 复制到 `stack_top` 起始的参数区再调用，与 OP_CALL 约定一致，一处覆盖全部调用点（需确认参数区容量 ≥ `nargs`）。
2. 或在个别调用点用 `kl_gc_protect_value` 保护临时值。

</details>
