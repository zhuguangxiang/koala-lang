# 140. 百万级 G 的栈 guard 方案：fence+hole 补丁会静默失效，建议 MADV_GUARD_INSTALL

← 返回 [问题列表](../issues.summary.md)

- [x] 复刻三种 guard 布局（mprotect / fence+hole / MADV_GUARD_INSTALL），实测 VMA、RSS、页表开销
- [x] 实证旧方案上限 ≈ 52.4 万 G（`vm.max_map_count = 1048576`）
- [x] 实证 fence+hole 补丁理想情况下 1 VMA/G，可建 100 万甚至 104 万个 region
- [x] 实证 patch 的两个缺陷：无关分配打断合并（回到 ~2 VMA/G）；hole 被单页 mmap 填充后 guard 静默失效（写入成功，无 SIGSEGV）
- [x] 实证 MADV_GUARD_INSTALL：100 万 G 仅 27 个 VMA，guard 可靠触发 SIGSEGV，本机内核 7.0 支持
- [x] 实施推荐方案：`kl_region_new` 优先 `MADV_GUARD_INSTALL`，旧内核（<6.13）回退现有 mprotect；不采纳 fence+hole
- [x] 百万级 G 的内存前提评估：实测 100 万空闲 G ≈ 12.5GB（RSS 4.5GB + 页表 8GB）；默认栈是否调小留作讨论（见已知限制）
- [x] 真实 koala 验证：100 万 G 仅 66 VMA、正常退出；LD_PRELOAD 屏蔽 madvise 强制回退路径正常；全量回归 lit 690/690 + C 13/13 通过

---

### 详细描述

<details>
<summary>📋 现象</summary>

fence+hole 补丁提议把 C 栈 guard 从「1 页 mprotect PROT_NONE」改成「1 页 RW fence + 1 页 munmap hole」，利用相邻 region 的 RW 合并把每 G 的 VMA 从 2 降到 1，从而把 G 上限从 ~52 万提到 ~100 万。实测结论：**VMA 计数推理成立，但保护可靠性不成立**，且存在更优方案。

</details>

<details>
<summary>🔬 最小复现</summary>

独立基准（不改 koala 源码）：[issue-140-vma_bench.c](issue-140-vma_bench.c)，复刻 `kl_region_new` 的 mmap 布局（8M C 栈 + 2M VM 栈，`MAP_NORESERVE|MAP_STACK`），三种模式 `old` / `patch` / `madv`，统计 `/proc/self/maps` 行数与 `/proc/self/status` 的 VmRSS/VmPTE。关键命令：

```bash
gcc -O2 -o /tmp/vma_bench issues/done/issue-140-vma_bench.c
/tmp/vma_bench old   600000            # 在 524275 个处 mprotect 失败（ENOMEM）
/tmp/vma_bench patch 1000000           # 成功，VMAs=1000027
/tmp/vma_bench patch 100000 interleave # 每两个 G 之间插一个无关 2 页 mmap：VMAs=299947
/tmp/vma_bench patch 100000 holefill faulttest  # hole 被填后写 guard 页：GUARD FAILED
/tmp/vma_bench madv  1000000           # 成功，VMAs=27（全部合并）
```

`holefill`：region 建好后做 200 次无关的单页 `mmap(NULL, 4K)`，检查是否落进某 region 的 hole；`faulttest`：fork 子进程写被填 region 的 hole 地址，看是否 SIGSEGV。

</details>

<details>
<summary>📊 验证（实测数据，kernel 7.0，max_map_count=1048576）</summary>

| 场景 | 结果 |
|---|---|
| old 50 万 | 成功，VMAs=1,000,026（2/G） |
| old 60 万 | **524,275 个处失败**，VMAs=1,048,577 触顶 |
| patch 50 万 / 100 万 / 104 万 | 均成功，VMAs≈N+27（1/G），100 万耗时 1.92s |
| patch 10 万 + interleave | VMAs=299,947 ≈ 3/(G+无关分配)，合并被打断，G 回到 ~2 VMA/G |
| patch 1 万 holefill × 30 次 | **10/30 次发生填充**（5~158 个 hole 被填），与 ASLR 布局相关，非确定性 |
| patch 10 万 holefill+faulttest × 3 次 | **3/3 次 GUARD FAILED**：被填 region 的 hole 写入成功，子进程正常退出 |
| madv 100 万 | 成功，**VMAs=27**（所有 region 合并为一个 VMA，guard 是 PTE 标记不分裂 VMA），耗时 1.11s |
| madv / old / patch faulttest | 均 SIGSEGV，guard 有效 |
| 每 G 触碰 2 页（10 万 G） | RSS ≈ 8KB/G；VmPTE：patch ≈ 4KB/G，madv ≈ 8KB/G（guard 标记预装页表） |

推算 100 万个活跃 G 的内存下限：RSS 8GB + 页表 4~8GB ≈ **12~16GB**（每 G 仅触碰 2 页的理想情况；真实 G 栈用得更深会更多）。本机 30GB 内存、可用 ~20GB，内存比 VMA 更先成为瓶颈。

</details>

<details>
<summary>🧠 根因</summary>

1. **hole 可被填充**：`munmap` 出来的 4K hole 是普通空闲地址空间，任何恰好 ≤1 页的无关 `mmap` 都可能落进去（内核 top-down gap 搜索在部分布局下优先选最高处的合适 gap，即 hole）。fence 页只能挡住「下一个 G 的整块 mmap」，挡不住单页分配。被填后该 G 的硬件 backstop 静默消失，栈溢出会写进邻居内存而不是崩溃。
2. **合并依赖分配顺序**：只有新 G 恰好紧贴上一个 G 且 fence 未缺页时才合并；G 创建之间穿插任何其他 mmap（线程栈、GC arena、动态库等）就回到 ~2 VMA/G，上限退回 ~50 万。
3. **余量极小**：100 万 G 时 VMAs=1,000,027，距上限 1,048,576 仅 ~4.8 万，进程其余映射稍多即触顶。
4. `MADV_GUARD_INSTALL`（Linux ≥6.13）把 guard 做成 PTE 标记：页保持 mapped、不分裂 VMA、不可被其他 mmap 占用，三个问题全部消除。

</details>

<details>
<summary>💥 影响</summary>

- 若采纳 fence+hole 补丁：约 1/3 的运行中会出现部分 G 的 guard 静默失效（实测），栈溢出从「立刻 SIGSEGV」退化为「踩坏邻居 G 的栈」，属难以排查的内存损坏；且 VMA 收益在真实运行时（穿插分配）不保证。
- 旧方案（现状）：G 上限 ~52.4 万，guard 可靠。
- 百万级 G 无论哪种方案都受内存约束（≥12GB 起步），需要配合更小的默认栈或按需栈。

</details>

---

### 修复方案

<details>
<summary>✅ 已实施</summary>

- `src/runtime/fiber.c`：新增 `region_guard`，guard 安装优先 `madvise(MADV_GUARD_INSTALL)`（编译期 `#ifdef` 保护旧头文件），失败回退 `mprotect(PROT_NONE)`；探测结果缓存于 `co_guard_madv`（首次并发竞争良性：幂等且写同值）。`kl_region_new` 改调 `region_guard`，布局不变（仍单页 guard）。
- `include/runtime/fiber.h`：注释说明两种 guard 安装机制。
- `kl_region_recycle` 的 `MADV_DONTNEED` 范围不含 guard 页，PTE 标记不受回收影响（pool 复用测试通过）。
- 不采纳 fence+hole 补丁（理由见根因 1/2），补丁未应用。

</details>

<details>
<summary>📊 验证（实施后，真实 koala，debug 构建）</summary>

| 场景 | 结果 |
|---|---|
| `bench/co_idle.kl` N=10 万，KOALA_THREADS=1 | peak live 100,002，**max VMAs=52**，RSS ≈ 448MB，exit 0 |
| 同脚本 N=100 万（/tmp 临时副本） | peak live **1,000,002**，**max VMAs=66**，RSS ≈ 4.5GB + VmPTE ≈ 8GB，exit 0 |
| LD_PRELOAD 屏蔽 madvise(advice=102) 强制回退 | 10 万 G 正常，VMAs=200,057（2/G，旧行为），exit 0 |
| `./build-debug.sh` | 无警告无错误 |
| `./test-debug.sh` 全量回归 | **lit 690/690 通过，C 单测 13/13 通过**（含 c_fiber / c_proc / c_proc_asan） |

结论：**G 提升到 100 万已达成**，VMA 不再是瓶颈（66 ≪ 1,048,576）；瓶颈转为内存（空闲 G 即 ~12.5GB）。

</details>

<details>
<summary>⚠️ 已知限制</summary>

- 旧内核（<6.13）回退 mprotect，G 上限仍 ~52 万（`vm.max_map_count=1048576` 时）；需要更多则运维调大 sysctl。
- 100 万空闲 G 实测 ~12.5GB（RSS 4.5GB + 页表 8GB）；活跃 G 栈用得更深会更多。默认 `KOALA_CO_CSTACK=8M` 是否调小（减 VA 与页表铺展）留作后续讨论，本次未改默认值。
- 单页 guard 对「单帧跳过整页」（如大 `alloca`）无保护，与原实现一致，软件界限检查（`c_stack_limit`）先行兜底。

</details>

<details>
<summary>🚫 曾否决</summary>

- fence+hole 补丁方案：VMA 推理正确但 guard 可被静默填掉（实测 3/3 GUARD FAILED），且合并收益依赖分配顺序，否决。方案细节与补丁原文存档如下（原补丁文件已废弃，原文以本块为准）。
- 每 G 独立 mmap 改为大块 slab 切分：可彻底消除 VMA 线性增长，但改动大、与现有 region 池/回收逻辑冲突，暂不优先。

**fence+hole 方案细节**

布局：guard 从 1 页扩为 2 页，`[ fence RW | hole(未映射) | C 栈 | VM 栈 ]`，hole 是第二页：

```text
 low address                                                        high address
 ┌───────┬──────┬──────────────────────────────────┬──────────────────────────────────────┐
 │ fence │ hole │   C stack (grows down) <────     │ ────> VM TValue stack (grows up)     │
 │  RW   │ (gap)│ c_stack_limit = lo+guard+margin  │ stack_base = mid    stack_limit = hi │
 └───────┴──────┴──────────────────────────────────┴──────────────────────────────────────┘
```

核心改动（仅 `kl_region_new`，其余逻辑不变）：

1. `guard = 2 * page`（原 `guard = page`），`total = guard + c_size + vm_size` 随之 +1 页；
2. 用 `if (guard) munmap((char *)p + co_cfg.page, co_cfg.page);` 替换 `mprotect(p, guard, PROT_NONE)`——把第二页挖成未映射 hole；
3. `fiber.h` 的布局图与 `Region.lo` / `Region.guard` 注释同步改为 fence/hole 描述。

补丁的原始论证（两点）：

1. **VMA 计数**：`vm.max_map_count`（~1M）限制的是 VMA 个数而非字节。mprotect 的 PROT_NONE guard 使每 region 分裂为 2 个 VMA 且阻断相邻合并（~52.4 万 G 触顶）；munmap 的 hole 不是 VMA，fence 仍是 RW，内核 top-down 分配把新 G 紧贴上一个 G，fence 与下方 G 的栈同权限合并，净 1 VMA/G，上限翻倍到 ~100 万。溢出保护等价：C 栈向下长入 hole 触发 SIGSEGV（SEGV_MAPERR），软件界限检查仍先行。
2. **fence 保持 hole 在内部**：若 hole 在 region 底边（lo），下一个 G 的 mmap 会把它填掉，所有栈连成一片、guard 静默退化；hole 下方垫一页 mapped fence 使其成为内部洞，「后来的 mmap 无法填它」。fence 永不被触碰（C 栈先在 hole 上崩溃），每 G 只花 4KB 地址空间、零 RSS。

否决依据（实测，见上文根因与验证）：论证 2 只对「下一个 G 的整块 mmap」成立，**挡不住任何 ≤1 页的无关 mmap**——30 次运行 10 次发生填充，10 万规模 3/3 次 GUARD FAILED（写被填 hole 成功、无 SIGSEGV）；论证 1 的合并依赖分配顺序，穿插无关分配即回到 ~2 VMA/G。最终采纳 `MADV_GUARD_INSTALL`（同样不分裂 VMA，且页保持 mapped 不可被占用）。

补丁原文（完整 diff，基于 fiber.h c9ccc694 / fiber.c 68fdf350）：

```diff
diff --git a/include/runtime/fiber.h b/include/runtime/fiber.h
index c9ccc694..c9b9f350 100644
--- a/include/runtime/fiber.h
+++ b/include/runtime/fiber.h
@@ -18,10 +18,14 @@ extern "C" {
  * Each coroutine owns one mmap Region holding both stacks:
  *
  *  low address                                                        high address
- *  ┌───────┬──────────────────────────────┬──────────────────────────────────────┐
- *  │ guard │   C stack (grows down) <──── │ ────> VM TValue stack (grows up)     │
- *  │ page  │ c_stack_limit = lo+G+margin  │ stack_base = mid    stack_limit = hi │
- *  └───────┴──────────────────────────────┴──────────────────────────────────────┘
+ *  ┌───────┬──────┬──────────────────────────────────┬──────────────────────────────────────┐
+ *  │ fence │ hole │   C stack (grows down) <────     │ ────> VM TValue stack (grows up)     │
+ *  │  RW   │ (gap)│ c_stack_limit = lo+guard+margin  │ stack_base = mid    stack_limit = hi │
+ *  └───────┴──────┴──────────────────────────────────┴──────────────────────────────────────┘
+ *
+ * guard = fence + hole (two pages). The hole is UNMAPPED (the hardware overflow
+ * backstop); the mapped fence below keeps it interior so a later per-G mmap cannot
+ * fill it. See kl_region_new for the VMA accounting behind this layout.
  *
  * A switch saves only the callee-saved state of the platform ABI and happens
  * only inside a native C call, which is a GC safepoint.
@@ -38,7 +42,7 @@ typedef struct _FiberContext {
 } FiberContext;

 typedef struct _Region {
-    /* mapping start (guard page when enabled) */
+    /* mapping start (fence page when guard enabled) */
     char *lo;
     /* mapping end, VM stack limit */
     char *hi;
@@ -46,7 +50,7 @@ typedef struct _Region {
     char *mid;
     /* total mapping bytes */
     size_t size;
-    /* guard bytes, 0 or one page */
+    /* guard bytes: 0, or two pages (mapped fence + unmapped hole) */
     size_t guard;
     /* C stack bytes, mid - lo - guard */
     size_t c_size;
@@ -71,7 +75,7 @@ typedef struct _RegionPool {
  */
 void kl_co_config(void);

-/* Allocate a fresh region (mmap, guard page, lazy commitment). */
+/* Allocate a fresh region (mmap, guard hole, lazy commitment). */
 Region *kl_region_new(void);

 /* Return a region to the pool (madvise DONTNEED) or munmap it when the pool is full. */
diff --git a/src/runtime/fiber.c b/src/runtime/fiber.c
index 68fdf350..4dc8e8f2 100644
--- a/src/runtime/fiber.c
+++ b/src/runtime/fiber.c
@@ -86,7 +86,9 @@ void kl_co_config(void)
 Region *kl_region_new(void)
 {
     kl_co_config();
-    size_t guard = co_cfg.guard ? co_cfg.page : 0;
+    /* two pages when enabled: a mapped fence + an unmapped guard hole */
+    size_t guard = 0;
+    if (co_cfg.guard) guard = 2 * co_cfg.page;
     size_t total = guard + co_cfg.c_size + co_cfg.vm_size;
     void *p = mmap(NULL, total, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
@@ -104,7 +106,41 @@ Region *kl_region_new(void)
     r->vm_size = co_cfg.vm_size;
     r->vg_id = -1;
     r->next = NULL;
-    if (guard) mprotect(p, guard, PROT_NONE);
+    /* Guard the C stack with an UNMAPPED hole kept INTERIOR by a mapped fence
+     * page below it. Layout: [ fence RW | hole | C stack | VM stack ], guard = 2
+     * pages, the hole is the second one. Two independent reasons:
+     *
+     * 1) munmap, not mprotect — VMA accounting. vm.max_map_count (~1M) caps the
+     *    NUMBER of kernel mapping entries (VMAs), not bytes.
+     *    - mprotect(p, page, PROT_NONE) keeps the guard MAPPED. A mapped page is
+     *      a VMA, and its differing permission splits the region into two VMAs
+     *      (PROT_NONE guard + RW stacks) and blocks merging with neighbours:
+     *      2 VMAs per G -> ~524k Gs hit max_map_count.
+     *    - munmap leaves the page an UNMAPPED hole, which is not a VMA. The
+     *      fence is still mapped RW, so within one region the hole would split
+     *      fence from stack (2 RW VMAs). But top-down packing lays each new G
+     *      directly below the previous one, making a G's fence contiguous with
+     *      the stack of the G below it; same RW flags, so the kernel merges them
+     *      and the fence adds no VMA of its own. Only the holes separate VMAs,
+     *      one per G: net 1 VMA per G (not 2) -> the cap doubles to ~1M.
+     *    Overflow protection is identical: the C stack grows down into the hole
+     *    and touching an unmapped address faults with SIGSEGV (SEGV_MAPERR), just
+     *    as a PROT_NONE page faults with SEGV_ACCERR. The software bound check
+     *    (c_stack_limit) still raises a graceful "stack overflow" first; the hole
+     *    is the hardware backstop for native paths that bypass it.
+     *
+     * 2) the fence page — keeping the hole interior. Each G is its own
+     *    mmap(NULL, ...), and the kernel lays these out top-down, packing each
+     *    new mapping against the lowest MAPPED page of the previous one. Were
+     *    the hole at the region's bottom edge (lo), the next G's mmap would fill
+     *    it; every hole gets filled, all stacks merge into one RW VMA, and
+     *    interior Gs lose the backstop (an overflow runs into a neighbour instead
+     *    of faulting) — silently degenerating to guard-off. One mapped fence page
+     *    BELOW the hole makes it interior (fence beneath, C stack above), so no
+     *    later mmap can fill it. The fence is never touched (the C stack faults
+     *    at the hole first): 4KB of address space per G, zero RSS.
+     */
+    if (guard) munmap((char *)p + co_cfg.page, co_cfg.page);
 #ifdef KOALA_HAVE_VALGRIND
     r->vg_id = VALGRIND_STACK_REGISTER(r->lo + guard, r->hi);
 #endif
```

</details>
