# 138. `with` 异常路径不调用 `__exit__`：mutex 锁泄漏致死锁

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复：异常（`panic`）unwind 不调用 `__exit__`，`with` 资源（锁 / 句柄）泄漏；正常结束 / `return` / `break` / `continue` 均正常释放
- [ ] 修复：VM 错误路径按活跃 `with` 栈逆序清理（先 `trace_here` 记录原始 pc、保护 `ks->exc`）
- [ ] 测试：新增 `test/test-run/test_with_exc.kl`，断言 `panic` 后 `try_lock()==true`、嵌套 `with` 都释放、异常 traceback 打印不变

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`with m { ... }` 体内抛异常时 `__exit__`（即 `unlock`）不被调用，mutex 永久上锁。实测对照（`KOALA_THREADS=2`）：

| 退出路径 | `m.try_lock()` | 是否释放 |
|---|---|---|
| 正常结束 | true | ✓ |
| `return` | true | ✓ |
| `panic`（异常） | **false** | ✗ 泄漏 |

这是 `with` 的**通用缺陷**，影响所有 `Withable` 资源（文件句柄、锁等），不止 mutex。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```kl
import "std/co"
let m = co.Mutex()
func boom() { with m { panic("x") } }
func main() {
    let t = co.spawn[any](boom); t.get()
    print(m.try_lock())   // 输出 false（锁泄漏）；期望 true
}
```

运行：`KOALA_THREADS=2 koala repro.kl` → `false`。后果：其它任务 `m.lock()` 永远 park → **死锁**。

</details>

<details>
<summary><b>🧬 根因</b></summary>

- `src/parser/irgen.c` 只在**正常块尾、return、break、continue** 处发射 `__exit__`：`build_with_exits`（3193）由 `emit_ir_return`（3217/3234）、`emit_ir_break`（4597）、`emit_ir_continue`（4620）、with 块尾（4710）调用。
- 异常走 VM 的 `goto error`（`include/runtime/vm_ops.h:520` 等）→ **直接跳出 dispatch 循环** → `trace_here(cf)`（`src/runtime/eval.c:215`）→ 返回 `error_value`，**根本不经过** IR 预埋的 `__exit__` 调用点。
- 真正的异常存于 `ks->exc`（Exception 对象）；`error_value` 只是 `{TAG_ERROR,-1}` 哨兵。traceback 由各帧 `error:` 处 `trace_here` 按 `cf->pc` 逐层累积，顶层 `print_exc_and_free`（`src/objects/excobj.c:225`）打印。

</details>

<details>
<summary><b>💥 影响</b></summary>

所有 `Withable` 资源在异常路径泄漏。对 G 级 `co.Mutex`（本轮新实现）后果尤其严重：临界区内 `panic` → 锁永久持有 → 其它任务死锁。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方案（纯 VM，推荐）</b></summary>

清理逻辑全在 VM 错误路径；编译器只加两个轻量标记 opcode 追踪活跃 `with`，**不在错误路径发射清理调用**（与“纯 IR 追加”的本质区别）。

1. **数据结构**（`include/runtime/vm.h`）：`KoalaState` 增 `WithEntry *withs; int nwiths, cap_withs;`，`WithEntry { CallFrame *cf; TValue res; }`。`cf` 标记所属帧，每帧只清理自己的 with。
2. **两个标记 opcode**：`OP_WITH_PUSH rs`（push `{cf, regs[rs]}`）、`OP_WITH_POP`（pop，断言栈顶.cf==cf）。irgen：`call __enter__` 成功后发射 PUSH；`build_with_exit` 改为 **POP → `call __exit__`**（POP 在前，避免 `__exit__` 抛异常时被二次清理）。
3. **VM 错误路径**（`eval.c` 的 `error:`）：
   ```c
   trace_here(cf);                 // ① 先按原始 pc 记 traceback
   Object *saved = ks->exc;        // ② 保护原异常
   while (nwiths>0 && withs[nwiths-1].cf==cf) {
       TValue res = withs[--nwiths].res;
       TValue r = kl_call_exit(res);          // 运行时解析 __exit__ 并调用
       if (is_error(&r)) ks->exc = saved;     // ③ __exit__ 抛异常→抑制，保留原异常
   }
   ks->exc = saved; result = error_value; goto done;
   ```
4. **正常打印保证**：先 `trace_here` 后清理（traceback 仍指向 panic 行）；保护 `ks->exc`；清理成功不产生额外帧 → 顶层照常打印原异常。

</details>

<details>
<parameter=summary><b>🧩 受影响文件</b></summary>

`include/runtime/vm.h`、`include/common/opcode_list.h`、`include/runtime/vm_ops.h`、`src/runtime/eval.c`、`src/parser/irgen.c`、`src/runtime/gc.c`（标记 withs，可选）、cgen/JIT（新 op）、`src/runtime/co/co_g.c`（G 结束兜底）、新增 `test/test-run/test_with_exc.kl`。

</details>

<details>
<summary><b>⚠️ 边界 / 已知限制</b></summary>

- `__exit__` 自身抛异常：默认抑制保留原异常（可选 suppressed 链）。
- 嵌套 with：栈天然 innermost-first。
- return 有值：IR 先算返回值再 POP+`__exit__`（保持现有语义）。
- **JIT**：第一步含 `with` 的函数 bail 到解释器保正确；第二步 JIT 错误尾声镜像同样清理。
- **尾调用复用帧**：需验证 with 栈 cf 标记在尾调用下正确（列为验证项）。
- 资源 TValue 已由帧局部变量 rooting，with 栈为冗余副本（GC 标记为保险）。
- 关联：`co.Mutex` 目前**非递归**（同任务二次 `lock()` 永久 park），属独立限制。

</details>

<details>
<summary><b>❌ 曾否决</b></summary>

**纯 IR 追加（A）无效**：`goto error` 一旦触发即跳出函数循环，body 之后追加的 `call __exit__` 在异常时根本不会执行。要让清理生效必须改 VM 错误路径，故归为纯 VM 方案。另一变体“每函数静态 with 表（pc 区间→资源寄存器）按出错 pc 查表清理”省运行时栈但需算 pc 区间，更繁琐，未采用。

</details>

<details>
<summary><b>✅ 验证</b></summary>

- 异常路径：`with m { panic }` → `try_lock()==true`；嵌套 a/b 都释放。
- 异常打印：traceback 仍指向 panic 行、`Error: boom` 不变（对照现有 traceback 测试）。
- 回归：正常 / return / break / continue 仍释放；全量 lit 685/685；`KOALA_THREADS=1..8`。

</details>