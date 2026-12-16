# 160. C 侧 `kl_safepoint_poll()` 缺少编译器屏障，普通堆访问可能越过安全点

← 返回 [问题索引](../issues.summary.md)

**状态清单**

- [x] 修复：poll 前后加 `__atomic_signal_fence(__ATOMIC_SEQ_CST)`
- [x] 新增回归测试（`c_poll_order`）：`-O2` 汇编检查 poll 前后的普通写入均保留且不越过 poll
- [x] 审计：JIT `rc_edge_flush()` 选择性回写下，回边 poll 时缓存寄存器中的对象引用对 GC 可见（结论：通过，见下方“JIT 审计”）

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

`kl_safepoint_poll()` 原为 `(void)*(volatile uint8_t *)kl_poll_page;`。C 内存模型中 volatile 只约束 volatile 访问之间的顺序，编译器可以把 poll 前后的普通堆读写移到另一侧，即越过缺页触发的 STW。10A.2 编译器顺序审计中发现，尚未实际复现漏标。

</details>

<details>

<summary>📍 影响范围</summary>

`src/runtime/eval.c`（函数入口、`JUMP_TO` 回边）、`src/runtime/co/co_p.c` 调度循环、`kl_leave_safepoint()` 末尾的 poll。JIT 生成的机器码顺序固定，不受影响，但根集合完整性另行审计。

</details>

<details>

<summary>🔎 JIT 审计</summary>

- `rc_wb_slot()` 只在 `rc_wb_tag(tag)` 为真时让副本保持 dirty，该函数只接受 bool、整数和浮点标记；对象引用的定义一律直接写入内存。
- 因此 `rc_edge_flush()` 只做选择性回写也不会漏掉引用：任何时刻 VM 栈内存都持有全部活跃引用。
- 寄存器中的 clean 副本与内存相同；GC 不移动对象，恢复后继续使用这些副本仍然有效。
- `emit_poll()` 先写 `ks->stack_top`（覆盖 `nlocals` 个槽），再读 poll 页；只破坏 rax/r11，不碰缓存寄存器。
- 结论：函数入口和回边 poll 时根集合完整。

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案</summary>

poll 读前后各加一次 signal fence：只阻止编译器重排，不生成 CPU 栅栏指令。缺页处理函数是本线程的信号处理函数，signal fence 正是 C11 中约束“线程与其信号处理函数”顺序的手段。使用 GCC 内建函数以兼容 C 和 C++ 头文件。跨线程 HB 仍由 stop gate 的 acq_rel CAS 提供。

</details>
