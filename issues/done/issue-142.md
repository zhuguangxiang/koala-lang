# 142. 降低 parked G 的 RSS：C 栈顶与 VM 栈底共享一个物理页

← 返回 [问题列表](../issues.summary.md)

- [x] 识破测量口径错误：`KOALA_THREADS=1` 无 worker M，`time.sleep` 阻塞唯一的 M，G 在 cancel 前从未运行；旧 4.52GB 是「已 spawn 未运行」G 的足迹（1 页 FiberFrame + ~0.5KB 堆/G）
- [x] 实测真 parked 基线（`KOALA_THREADS=2`）：100 万 G RSS 8.57GB ≈ 2 页栈 + 0.5KB 堆/G；pagemap 证实未运行 G 每 region 仅 1 页常驻
- [x] 实施方案 A：`mid` 下移 `page/4` 落入页内，C 栈得边界页低 3/4、VM 栈得上 1/4；`c_size`/`vm_size` 改报可用尺寸，布局不变式保持
- [x] 100 万真 parked G RSS 8.57 → 4.57GB（−47%），debug/release 一致；pagemap 证实每 region 仅 1 页常驻；未运行足迹与 VmPTE 均不变
- [x] 测试：`test_fiber.c` 新增 `test_shared_page`、main region 断言改查尺寸和；`test_interpreter_stack_tail.kl` 边界 14562 → 14569（VM 栈 +64 槽）
- [x] 全量回归 lit 691/691 + C 13/13（debug 与 release 均通过）
- [x] 文档：并发设计 §5.3/§5.4（中英）、`koala_co_perf.md` 头部口径更正、`bench/co_idle.kl` 运行说明改 `KOALA_THREADS=2`

---

### 详细描述

<details>
<summary>📋 现象</summary>

issue #141 落地后，100 万「空闲 G」RSS 仍为 4.52GB（≈4.5KB/G），调小 C 栈只省页表不省 RSS。目标：让 1M 并发 G 更便宜。

</details>

<details>
<summary>🧠 根因一：测量口径错误（旧 4.52GB 不是 parked G）</summary>

- `KOALA_THREADS` 计的是 **M 总数（含主 pthread m0）**：`kl_threads_start(n)` 只起 n−1 个 worker。`=1` 时系统里只有 m0。
- `time.sleep` 是阻塞式 `nanosleep`（`src/modules/time.c`），直接阻塞当前 M。于是 sleep 期间**没有任何 M 去跑 G 队列**；所有 idle G 直到 `blocker.cancel()` 之后才首次被调度，`get()` 立即返回，从未 park。
- 证据：`KOALA_CO_STATS=1` 报 `switches = N+2`（每 G 仅被 resume 一次）；pagemap 显示每个 region 只有第 128 页常驻——那是 spawn 时 `kl_fiber_init` 写 `FiberFrame` 触碰的 C 栈末页，VM 栈页从未被写。
- 因此旧数据（含 `koala_co_perf.md` 的 4.58KB/task 与 #141 的 4.52GB）测的都是「已 spawn 未运行」G：1 页栈 + ~0.5KB 堆。真 parked 基线（`KOALA_THREADS=2`）为 **8.57GB ≈ 2 页栈 + 0.5KB 堆/G**。
- 附带陷阱：`"parked"` 打印在 sleep 结束之后，此刻 G 正在被唤醒退出、region 批量回收，smaps/pagemap 若在此刻采样会读到 teardown 中的假数据；应在 sleep 中段采样。

</details>

<details>
<summary>🧠 根因二：parked G 触碰 2 个物理页</summary>

旧布局 `mid` 页对齐：park 路径的 C 链（`co_main → kl_call_code → _eval_frame → get → kl_park → mcall`）写在 `mid` 之下 → 触 1 页；VM 栈首帧 locals 写在 `mid` 之上 → 再触 1 页。合计 8KB/G，与 C 栈配置大小无关。

</details>

<details>
<summary>📊 验证（100 万 G，峰值采样 /proc/status，kernel 7.0）</summary>

| 口径 | 构建 | A 前 RSS | A 后 RSS | VmPTE（前后不变） |
|---|---|---|---|---|
| 真 parked（THREADS=2） | debug | 8.57GB | **4.57GB（−47%）** | 5.01GB |
| 真 parked（THREADS=2） | release | —（触页模式与构建无关） | **4.57GB** | 5.01GB |
| 已 spawn 未运行（THREADS=1） | debug | 4.52GB | 4.52GB | 5.01GB |
| 已 spawn 未运行（THREADS=1） | release | 4.52GB | 4.52GB | 5.01GB |

pagemap（100k G、THREADS=2、sleep 中段）：A 后每 region 恰好 1 页常驻（第 128 页 = 共享页，`FiberFrame` 与首批 locals 同页）；debug 的 park C 链也装进共享页的 3K C 侧。

</details>

---

### 修复方案

<details>
<summary>🛠️ 实施（已落地）</summary>

- `src/runtime/fiber.c` `region_new`：`vm_head = page/4`；`mid = lo + guard + c_size − vm_head`；`r->c_size = c_size − vm_head`、`r->vm_size = vm_size + vm_head`（可用尺寸）。映射总大小、guard 位置、`MADV_DONTNEED` 回收范围、池复用语义全部不变；`mid == lo + guard + c_size`、`hi == mid + vm_size` 不变式保持。`page/4` 是 16 的倍数，`FiberFrame`（16 字节对齐）与 `TValue`（16 字节）均安全。
- 边界影响：可用 C 栈 −1K（512K → 511K，深度影响可忽略）；VM 栈 +1K（131072 → 131136 槽）。`test_interpreter_stack_tail.kl` 是按旧容量精调的边界测试，`descend(14562)` 不再溢出，改为 `descend(14569)`（14570×9=131130 仍装得下，+16=131146 溢出，错误位置仍在 descend），解释器与 JIT 两条 RUN 路径均验证。
- `test/test-c/test_fiber.c`：新增 `test_shared_page`（mid 页内 16 对齐、C 栈末字节与 VM 栈首字节同页）；`test_main_region` 尺寸断言改查 `c_size + vm_size == 1M + 2M`（可用尺寸不再等于配置值）。
- 文档：`docs/Koala_Concurrency_Plan{,_zh}.md` §5.3 共享页说明 + §5.4 可用尺寸注记；`docs/koala_co_perf.md` 头部 ③ 与口径更正；`bench/co_idle.kl` 运行说明改 `KOALA_THREADS=2` 并解释原因。

</details>

<details>
<summary>🧭 剩余项（不属于本条，另立 issue 讨论）</summary>

- 堆侧 ~0.5KB/G（`KoalaState`/`CallFrame`/`Region` 等）：方案 D（瘦身结构、slab 化 CallFrame）。
- VmPTE ≈ 5GB/百万 G：地址空间布局问题（guard PTE 标记 + 栈顶同 2MB 窗口已是最优），进一步需缩小每 G 预留地址空间。
- `KOALA_THREADS=1` 下 `time.sleep` 阻塞唯一 M 导致其他 G 饿死：属调度语义（sleep 是否应让出 M），本条仅改 bench 注释绕过，未改运行时。

</details>
