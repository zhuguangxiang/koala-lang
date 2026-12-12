# 143. 协程创建吞吐：测量归因与优化方案（报告口径 Go 5–6× 差距）

← 返回 [问题列表](issues.summary.md)

- [x] 拆分测量：纯 spawn / park / 唤醒 / 回收分段归因（V1–V4 变体 × THREADS=1/2 × 3 次中位 + strace + callgrind，release JIT）
- [x] 定位瓶颈：per-P 池在生产者-消费者模式下零命中、munmap/mmap 争进程级 mmap_lock、wakep 每 spawn 一次 futex、回收对整块 2.5MB 做 MADV_DONTNEED
- [x] 发现基准公平性问题：Go `co_idle.go` sleep 后直接退出（弃置 parked g，不回收），koala 退出等待全部 G；报告 §6「创建吞吐 5–6×」口径不对等，纯 spawn 对比约 2.5×
- [ ] 优化实施缓议（2026-12-08 用户决定暂不做，纯 spawn 2.5× 差距可接受）：候选 A–E 已量化留档，将来需要时再启动
- [x] `koala_co_perf.md` §6 口径修正（双口径 + 退出语义注记，§1/§7/§8/§10 同步）
- [x] 附加评估：stackless「loop 化」降单 G 内存（4.57KB）的可行性分析，结论缓议（见「曾否决 / 缓议」）

---

### 详细描述

<details>
<summary>📋 现象</summary>

`koala_co_perf.md` §6：Koala 创建吞吐 ≈10 万/s，Go ≈56–61 万/s（5–6×）。该速率用 `N / (墙钟 − sleep)` 估算，混入了 park/唤醒/回收，不是纯创建速率。目标：弄清时间花在哪，评估优化空间。

</details>

<details>
<summary>🔬 测量矩阵（N=100k，release JIT，3 次中位，KOALA_GC_PARK=1e9）</summary>

变体脚本在 `/tmp/perf_refresh/v{1..4}_*.kl`（V1=原 co_idle 结构+分段计时；V2=每 G 独立预锁 mutex，无共享锁争用；V3=G 立即结束+列表 get；V4=串行 spawn-join 稳态）。

| 测量 | THREADS=1 | THREADS=2 |
|---|---|---|
| V1 spawn 段（全部 G 存活，逐 G 新 mmap） | 329 ms（3.3 µs/G） | 414 ms（4.1 µs/G，24.5 万/s） |
| V2 spawn 段（无锁争用） | 323 ms | 405 ms |
| V3 spawn 段（worker 并发跑完+回收，池 256） | 293 ms + drain 419 ms | **603 ms** + drain 67 ms |
| V3 spawn 段 + `KOALA_CO_POOL=100000` | — | **424 ms（−30%）** |
| V4 全生命周期（稳态，池命中） | **1.65 µs/G（60 万/s）** | 3.2 µs/G |
| V4 + `KOALA_CO_POOL=0`（禁复用） | 5.2 µs/G | — |
| V1 全墙钟 + `KOALA_CO_POOL=100000` | — | 2134 ms vs 基线 2460 ms（−13%） |
| V1 spawn 段 + `KOALA_CO_GUARD=0` | 278 ms（guard ≈0.5 µs/G） | — |
| V1 spawn 段 + 小栈（C 64K + VM 256K） | 247 ms（mmap/页表尺寸效应 ≈0.8 µs/G） | — |

strace -c（100k）：
- V1/T1：mmap 10 万 @1.6 µs、madvise 20 万 @2.3 µs（guard 安装 + 退出 DONTNEED）、munmap 10 万 @3.3 µs。
- V1/T2：futex **36.2 万** @14 µs（6.5 万 EAGAIN），其余同上。
- V3/T2：mmap/munmap/madvise 仍为 10 万/10 万/20 万 → **池复用零命中**（worker 回收到自己的 per-P 池，main P 池空，逐 G 新 mmap；池满 256 后 worker 逐 G munmap）。

callgrind（V4/T1，N=10k，4357 Ir/G）：libc malloc/free 家族 ≈25%、pthread_mutex lock/unlock ≈7%、`gc_alloc_block` 3%、`spawn_with_region` 2.4%、`schedule` 2%、`kl_fiber_switch` 1.9%。

</details>

<details>
<summary>🧠 根因归因（每 G 成本拆解）</summary>

1. **批量全存活模式**（报告基准）：每 G 新 mmap ≈1 µs + guard 安装 ≈0.5 µs + 页表页分配；用户态（gc_alloc、fiber_init、runq、解释器循环）≈1.8 µs → 纯 spawn 3.3 µs/G（T1）。退出时每 G 全范围 `MADV_DONTNEED`（2.5MB，≈3 µs）+ 超出 `pool_max=256` 的 munmap ≈3 µs + unpark futex ≈2 µs → 退出段 ≈8 µs/G。**报告的 10 µs/G 里 spawn 只占 4 µs**。
2. **per-P 池失衡 + mmap_lock 争用**：回收进 worker 自己的池（满 256 即 munmap），main P 池永远空。worker 的 munmap 与 main 的 mmap 争**进程级 mmap_lock**，把 V3/T2 的 spawn 拖到 6 µs/G；大池（免 munmap）立降 30%。
3. **wakep 无节流**：每次 spawn 都尝试 futex 唤醒空闲 M（T1→T2 spawn +0.8 µs/G；V1/T2 futex 36 万次）。Go 有 spinning-M 节流。
4. **回收全范围 DONTNEED + 复用重新缺页**：V4 禁池 5.2 µs vs 池命中 1.65 µs，差 3.5 µs/G 即 mmap+guard+DONTNEED+munmap+缺页的总和。浅栈 G 实际只写过 1–2KB，却对 2.5MB 做 DONTNEED。
5. **用户态分配路径**：malloc/free 家族占稳态 Ir 25%（KoalaState GC 块、每 spawn 的 mutex init 等）。

</details>

<details>
<summary>⚠️ 基准公平性（报告 §6 口径不对等）</summary>

- Go `bench/go/co_idle.go`：打印 "parked" 后 main 返回，**进程直接退出，弃置全部 parked goroutine**，不付唤醒/回收成本。
- Koala：「process does not end while a G is alive」（`src/runtime/co/co_p.c`），退出前唤醒并跑完全部 G、逐个回收 region。
- 因此 `N/(墙钟−sleep)` 让 Koala 承担全生命周期、Go 只承担 spawn+park。**纯 spawn 对比：Koala 24.5 万/s（T2）vs Go 56–61 万/s ≈ 2.5×，而非 5–6×**；稳态串行 spawn-join（V4/T1）Koala 已达 60 万/s，与 Go 相当。

</details>

---

### 修复方案

<details>
<summary>🛠️ 候选方案（待选定，预期收益已量化）</summary>

| # | 方案 | 预期收益（实测依据） | 风险 |
|---|---|---|---|
| A | **池跨 P 平衡**：per-P 缓存 + 全局 depot（Go mcache/mcentral 式），或提高默认 pool_max 并允许溢出转移 | V3/T2 spawn −30%、退出段 −13%（大池对照实测）；消除 mmap_lock 争用 | 中：全局 depot 锁设计，须避免新争用点 |
| B | **回收部分清零**：记录 VM 栈高水位，浅栈回收改 memset 已用段（~1–2KB，~100ns）替代全范围 DONTNEED（~3µs）+ 复用缺页；深栈仍 DONTNEED | V4 1.65→~1.2 µs/G；批量退出段显著下降 | 中：高水位跟踪；VM 栈须保持全 nil 语义（TAG_NIL==0） |
| C | **wakep 节流**：已有 M 在自旋/找活时不再 futex 唤醒 | spawn −0.8 µs/G（T1→T2 差值），futex 大减 | 中：调度器正确性，需多线程回归 |
| D | **slab 批量 mmap**：一次 mmap K 个 region 摊销 syscall/mmap_lock；紧凑布局可同时降 VmPTE | mmap ≈1 µs/G 摊销；页表收益待测 | 高：布局改动与 #142 交互 |
| E | **每 G 堆瘦身**：KoalaState/CallFrame 精简、slab 分配 | 稳态 Ir 的 malloc 家族 25% 中的一部分 | 中 |
| F | **报告口径修正**（仅文档）：§6 双口径（纯 spawn / 全生命周期），注明 Go 退出不回收 | 消除 5–6× 的误导，纯 spawn 差距 ≈2.5× | 无 |

</details>

<details>
<summary>📐 决定（2026-12-08）</summary>

用户决定：**不做优化**——纯 spawn 口径差距仅 2.5×，可接受。只落地 F（报告双口径修正，已完成）；A–E 连同量化数据留档，将来需要时再启动。

</details>

<details>
<summary>🚫 曾否决 / 缓议：stackless「loop 化」降单 G 内存</summary>

追加讨论：parked G 4.57KB 能否靠「执行改 loop 方式」（stackless：Koala→Koala 调用不再递归 C 函数，同一 `_eval_frame` 循环内压帧）降低？分析结论：

- **单改 loop 降不了 RSS**：4.57KB = 4KB（per-G mmap region 最少常驻 1 页，#142 pagemap 证实）+ ~0.5KB 堆。去掉 C 调用链后 VM 栈仍要至少 1 页。
- 要降到 ~1.5–2KB/G 须**同时**把 VM 栈改为堆上小块（初始 ~1KB、拷贝扩容），并消除 per-G 页表（~5KB/G）。附带收益：创建路径省掉 mmap/guard/DONTNEED（≈3.5µs/G）。
- 难点：① native 函数内 park（`mutex.c` 的 `lock()`、`task.get()` 直接 `kl_g_park`，C 帧在栈上）；② C 回调 Koala（`kl_call_code` 多处调用方）；③ JIT 帧在 C 栈上递归、`rbx` 直持 regs 指针；④ VM 栈扩容需重定位 CallFrame regs / `stack_top` / JIT 寄存器。
- 路线：混合 stackless（仅 C/JIT 场景按需借 C 栈）工作量大、需改 `kl_g_park` 语义为 continuation；完全 stackless 相当于重写 runtime 调用约定。
- **用户决定暂缓**（2026-12-08）。若将来重启，先做 parked G 的 park 点分布测量（纯解释器帧 / native 内 / JIT 帧占比），再定路线。

</details>
