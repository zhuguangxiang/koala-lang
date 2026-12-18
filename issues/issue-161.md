# 161. `_incr_stack_top` 槽调用清零开销审计（P4：受调用约定约束，微优化暂缓）

← 返回 [问题列表](issues.summary.md)

- [x] callgrind 量化：map_ops memset 4.69%（`_incr_stack_top`≈4.5%）、alloc_list 3.37%（≈2.5%）；dict/list item 操作均为 CFunc，逐调用 memset 唯一来源是 `_incr_stack_top`
- [x] GC 正确性分析：bump + memset 受调用约定约束，不可移除或条件化（issue-158 已论证）
- [ ] tag-only 内联微优化（小 M，预估 map≈3% / alloc≈2%）：用户决定暂缓（2026-12-17），收益有限，优先做 P3

> 来源：JIT 低成本优化分析的 P4 项（`_incr_stack_top` 清零审计）。本条为**审计结论记录**，非缺陷：memset 是 issue-158 调用约定不变量的必要实现，仅存在一个可选的微优化空间。

---

### 详细描述

<details>
<summary><b>📊 量化</b></summary>

release，`KOALA_THREADS=1 KOALA_JIT=1`，callgrind：

| 基准 | 总 Ir | memset 占比 | 归因 |
|---|---:|---:|---|
| map_ops | 1,067,000,055 | 4.69%（50.1M） | `dictmap_resize`≈2M，**`_incr_stack_top`≈48M≈4.5%** |
| alloc_list | 724,835,410 | 3.37%（24.4M） | list realloc 一部分，**`_incr_stack_top`≈2.5%** |

`_dict_set_item` / `_dict_get_item` / `_list_append` / `_list_getitem` 都是 **CFunc**，`kl_call_slot` 走 `kl_call_cfunc`，不推 koala 帧、不调 `kl_frame_clear_stale`。因此这些基准里逐调用的 memset **唯一来源就是 `_incr_stack_top`**（`include/runtime/abstract.h:22`）。JIT 路径经 `kl_jit_slot3` / `kl_jit_get_item_imm` → `kl_call_slot`，同样命中。

复现：

```bash
source env.sh
KOALA_THREADS=1 valgrind --tool=callgrind --callgrind-out-file=/tmp/p4_cg_map.out \
    ./build/release/bin/koala bench/map_ops.klc
callgrind_annotate --inclusive=yes /tmp/p4_cg_map.out | head -30
```

</details>

<details>
<summary><b>🔍 根因与约束</b></summary>

`_incr_stack_top` 在 `kl_call_slot` 里先 `stack_top += M`（M = 当前帧 `max_call_args`），再 memset `[新 top, 新 top + M)`（截到 `stack_limit`）。两步都必要：

1. **bump 保护实参**：把栈顶推过实参区，嵌套槽调用（如 dict 的 `__hash__` / `__eq__`）经 `kl_call_code` 在 `top + M` 建帧时不会覆写仍存活的实参，且实参仍落在 GC 扫描上界内被 rooted。
2. **memset 清新暴露区**：GC 上界从 `top + M` 升到 `top + 2M`，`[top + M, top + 2M)` 可能含已返回帧的 stale 引用，重新进入扫描范围前必须是 nil（issue-158 不变量，`test_gc_stale_slot_call.kl` 证明）。

issue-158 结案明确：要去掉这两处 `max_call_args`，须把 `gc_mark_stack` 上界改为 `stack_top`，并让所有构造参数路径（`OP_CALL` 逐参数、CFUNC 调用、JIT helper）写入时推高 `stack_top`，即**改整个调用约定**，不在低成本优化范围内。故 memset **不能直接移除或条件化**。

</details>

---

### 修复方案

<details>
<summary><b>🧭 审计结论</b></summary>

- 现状 memset 是调用约定不变量的必要实现，**无安全的移除/条件化路径**（除非重写调用约定，成本高、风险大）。
- 唯一安全的微优化：P1 式**内联 tag-only 清零**。TValue 的 tag 在偏移 0（8 B），`TAG_NIL == 0`，`gc_mark_value` 先读 tag（`is_ref` / `is_intf` 均 tag-based，`include/runtime/object.h:124-127`，payload 仅在引用时读）。对小 M（如 ≤8）用内联循环写 `tag = 0` 替代 libc `memset`（省调用开销 + 写字节减半），大 M 回退 memset。预估 map≈3% / alloc≈2%，低风险、与 P1 一致。

</details>

<details>
<summary><b>⏸️ 未实施（用户决定暂缓，2026-12-17）</b></summary>

tag-only 内联微优化收益有限（约 map 3% / alloc 2%），且属 GC 敏感区。用户选择**跳过**，把本审计结论记录在案，优先做 P3（tak 残余差距归因，见 [issue-160](issue-160.md)）。如后续调用密集场景成为瓶颈，再按上述方案实施，并补 `test_gc_stale_slot_call.kl` 等 GC 回归 + map_ops / alloc_list 的 A/B。

</details>
