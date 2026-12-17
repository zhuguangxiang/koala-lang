# 158. 新建调用帧残留旧引用被 GC 当作根：`gc_mark` 断言 `hdr->color != 0`

← 返回 [问题列表](../issues.summary.md)

- [x] 普通调用：`_new_frame()` 经 `kl_frame_clear_stale()` 清理新纳入扫描范围的槽
- [x] 解释器尾调用：`OP_TAIL_CALL` 帧变大时清理
- [x] JIT 尾调用 helper：`kl_jit_tail_call()` 帧变大时清理
- [x] 回归用例：`test_gc_stale_frame_slot.kl`、`test_gc_stale_tail_call.kl`、`test_gc_stale_out_args.kl`（默认 JIT 与 `KOALA_JIT=0` 各一条 RUN）
- [x] JIT 直接调用 / 自调用：`emit_direct_call`、`emit_self_call` 经 `emit_frame_clear()` 调用 `kl_frame_clear_stale()`
- [x] JIT 自调用专项用例：`test_gc_stale_self_call.kl`（`rec()` 只调用自身，按 `self_only` 编译）
- [x] 性能测量：按决定不做（2026-12-16），未取得数据
- [x] `_incr_stack_top` 路径：`kl_call_slot()` 推高 `stack_top` 后清理新进入扫描范围的槽；用例 `test_gc_stale_slot_call.kl`
- [x] 全量回归：Debug / Release lit 698/698、CTest 16/16；ASAN lit 698/698、CTest 15/15，无 ASan / LSan 报告

> 来源：CMS 实验分支（`wip/gc-cms-v1`，原编号 issue 164）压测偶发断言，定位为 VM 栈帧问题后移到本分支。FULL 模式下用 `gc.collect()` 即可稳定复现，与 CMS 无关。

---

### 详细描述

<details>
<summary><b>🐞 现象</b></summary>

Debug 构建触发：

```text
src/runtime/gc.c:389: gc_mark: Assertion `hdr->color != 0' failed.
```

被标记的块颜色为 0、payload 被填成 `0xDB`，即已被 Sweep 释放的 slot。Release 构建没有断言，会读到悬空指针。

</details>

<details>
<summary><b>🔍 根因</b></summary>

`gc_mark_stack()` 扫描 `[stack_base, stack_top + 最内层帧 max_call_args)`。

1. 一次深层调用在高处栈槽写入对象 X 的引用后返回，`stack_top` 下降，槽里的值没有清掉。
2. 之后某轮 GC 的扫描上界低于这个槽，X 不可达，被正确回收。
3. 新建一个更大的帧，扫描上界升高，这个槽重新进入扫描范围，但新帧还没写过它。
4. 新帧在入口 safepoint（或写寄存器前调用 `gc.collect()`）时，GC 把旧值当成根，标记到已释放的 slot。

问题不在 GC 扫描逻辑：寄存器"先写后读"保证程序本身不会读到旧值，但 GC 会扫描还没写过的寄存器。修复不变量：**一个栈槽重新进入扫描范围之前必须是 nil**。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```bash
source env.sh
KOALA_JIT=0 ./build/debug/bin/koala test/test-run/test_gc_stale_frame_slot.kl          # 普通调用
KOALA_JIT=0 ./build/debug/bin/koala --no-inline test/test-run/test_gc_stale_tail_call.kl # 尾调用
KOALA_JIT=0 ./build/debug/bin/koala --no-inline test/test-run/test_gc_stale_out_args.kl  # 出参区
```

三个用例的共同结构：`deep()` 用 16 个寄存器保存 list 后返回 → `gc.collect()` 回收这些 list → 调用一个扫描范围更大的函数，在写寄存器之前先调 `gc.collect()`。尾调用和出参区用例需要 `--no-inline`，否则被调函数会被内联，不产生对应的调用路径。

| 用例 | 覆盖 | 修复前 | 修复后 |
|---|---|---|---|
| `test_gc_stale_frame_slot.kl` | 新帧 locals | 断言 | `8240` |
| `test_gc_stale_tail_call.kl` | `OP_TAIL_CALL` 扩帧 | 断言 | `8240` |
| `test_gc_stale_out_args.kl` | 被调帧出参区 | 断言 | `1780` |

默认 JIT 下 `test_gc_stale_frame_slot.kl` 仍断言失败（gdb：最内层帧 `probe` 已 JIT 编译，失效槽下标 5 正是建帧前扫描上界，帧由 JIT 直接调用内联建立，不经过 `_new_frame()`）。

</details>

---

### 修复方案

<details>
<summary><b>✅ 已实施</b></summary>

`src/runtime/eval.c`：

- `vm_clear_grown(old_end, new_end)`：把 `[old_end, new_end)` 清成 nil（`TAG_NIL == 0`）。
- `kl_frame_clear_stale(locals, caller, callee)`（导出，声明在 `include/jit/jit.h`）：清 `[locals + caller max_call_args, locals + callee nlocals + callee max_call_args)`，`caller` 为 NULL 时起点为 `locals`。`_new_frame()` 调用它。
- 尾调用：`OP_TAIL_CALL`（`include/runtime/vm_ops.h`）与 `kl_jit_tail_call()` 在 `memmove` 参数之后清 `[旧帧 nlocals + 旧 max_call_args, 新帧 nlocals + 新 max_call_args)`。自尾调用（`flg == 0`）不扩帧，不处理。

两处 `max_call_args` 都不能去掉：

| 项 | 作用 | 去掉的后果 |
|---|---|---|
| caller 的 `max_call_args`（起点） | 原地传入的 `self` 和实参就在这里，本来就在扫描范围内 | 清零从 `locals[0]` 开始，参数被清成 nil，必现 `to_obj` 断言（已实测） |
| callee 的 `max_call_args`（终点） | GC 扫描被调帧出参区 | 出参区残留旧引用，`test_gc_stale_out_args.kl` 3/3 断言失败（已实测） |

要两处都去掉，得先把 `gc_mark_stack` 上界改为 `stack_top`，并让所有构造参数的路径（`OP_CALL` 逐参数、CFUNC 调用、JIT helper）在写入时推高 `stack_top`，即改整个调用约定，不在本 issue 范围内。

</details>

<details>
<summary><b>✅ 后续实施与结案（2026-12-16）</b></summary>

1. **JIT（已实施）**：`src/jit/jit.c` 新增 `emit_frame_clear()`，在 `emit_direct_call`、`emit_self_call` 的栈检查之后、建帧与调用之前，调用 `kl_frame_clear_stale(rbx + nlocals, caller_co, callee_co)`（自调用时 caller 与 callee 相同）。`OP_CALL` 不是寄存器缓存感知指令，进入前缓存已全部写回，只破坏临时寄存器，调用后重新加载 `rax = ks`。直接调用的慢路径（`kl_call_code`）会在 `_new_frame` 中再清一次，结果相同。自调用用例 `test_gc_stale_self_call.kl`（元组代替 list，保证 `rec()` 按 `self_only` 编译）：临时关掉 `emit_self_call` 的清理时默认 JIT 断言失败，恢复后输出 `53020`。
2. **`_incr_stack_top`（已实施）**：`include/runtime/abstract.h` 的 `_incr_stack_top()` 推高 `stack_top += M` 后，清零 `[新 stack_top, 新 stack_top + M)`，即扫描上界从 `top + M` 升到 `top + 2M` 时新进入范围的一段，上界截到 `stack_limit`。用例 `test_gc_stale_slot_call.kl`：类的 `__eq__` 经 `kl_call_slot` 调用，在写寄存器前调 `gc.collect()`；修复前默认 JIT 与 `KOALA_JIT=0` 均断言失败，修复后输出 `1800`。
3. **回归**：Debug / Release lit 698/698、CTest 16/16；ASAN lit 698/698、CTest 15/15（`c_wsdeque_tsan` 按设计不编入 ASAN），无 ASan / LSan 报告。
4. **性能**：未测量，按决定结案。新增开销为 JIT 每次直接调用 / 自调用多一次 C 调用，`kl_call_slot` 每次多一次 `memset`；如后续发现调用密集场景退化，另开 issue。

</details>
