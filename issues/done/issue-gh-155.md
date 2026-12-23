# gh-155. cms 串/bytes 大块路径错配：高 churn 小串打穿全局 gc.lock 护送（已修复，str_concat cms≥stw）

→ [返回索引](../issues.summary.md)

- [x] 优化 cms 串/bytes 高 churn 负载的大块路径错配（str_concat 单 P 慢 stw 2×），消除每串全局 gc.lock 护送，使 cms 在该场景≥stw —— **已修复（2026-12-24）**：①`GC_SMALL_MAX` 2048→21760（186 类）使串/bytes 落 per-P span 无锁快路径；②大块出生改 per-P `large_births` 无锁挂链 + STW 归并；③空 span 保留阈值随 `max_size/16` 缩放消除 MADV_DONTNEED 页错误风暴。复测 str_concat 单 P cms 20.3 / stw 20.9ms（**1.03× 反超**）、4P cms 21.5 / stw 21.7ms（1.01×），GC 线程累计 23.2→**2.43ms**、futex 16405→292
- [x] 优化后复测吞吐/停顿 + 三套 gate + 压力门槛，确认 cms 无已知回归场景 —— **已完成**：7 基准 4P release cms≡stw 逐位一致；三套 gate 全绿（lit 745/0/1、C 18/18·18/18·17/17、0 ASan 报告）；压力 debug 0/90、asan 0/720（40 次达门槛）；基准矩阵停顿/吞吐无回归（gh-153 已修 map 系停顿）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`bench/str_concat.kl`（20000 次不可变串拼接，串长 1..20000，存活集极小）单 P：**stw 14.1ms / cms 28.2ms / Go 15.8ms**——cms 慢 stw **2.00×**、慢 Go 1.78×。多 P（P=4）仍 1.39×。这是 co_perf 实测中 cms **唯一**的吞吐回归场景（map 系停顿回归已由 gh-153 修复）。

GC stats 对比：stw 24 周期 GC 累计仅 **1.2ms**、used 恒 ~200KB（存活 ~22 对象，stw 最优情形）；cms 23 周期 GC 线程累计 **22.8ms**、used 峰值 **10.7MB**。stw 在此类负载近乎免费，cms 的并发机构反成纯开销。

</details>

<details>
<summary><b>🧩 机制（代码 + strace + taskset 实证）</b></summary>

1. **路径错配（根源）**：`gc_alloc_bytes → gc_alloc_block`（gc_cms.c:473），分流阈值 `GC_SMALL_MAX=2048`：`size <= GC_SMALL_MAX && ts->p` 走 per-P span 小对象快路径（无锁），否则走大块路径。str_concat 串长 1..20000，>2KB 的 ~18000 次分配（≈99% churn 字节）每次 = `calloc + 全局 gc.lock 挂 large_list`（gc_cms.c:519-562）。大块路径本为「少量大对象」（list backing）设计，此负载把它变成**高频小大块流**。
2. **批量清扫锁护送（主因）**：`gc_co_sweep_large` 每批持 gc.lock 扫 ≤`GC_LARGE_SCAN=64` 节点/取 ≤`GC_LARGE_BATCH=8` 垃圾，放锁 free 后 `sched_yield()` 再来一批。CO_SWEEP 期 mutator 继续分配，每条 >2KB 串抢同一把 gc.lock → 与清扫批锁形成 futex 护送。**strace 实证：cms 16847 次 futex + 2203 次 sched_yield，stw 仅 6 次 futex、0 yield**（stw 清扫停世界、mutator 不跑，零争用）。
3. **浮动垃圾放大**：CO_MARK/CO_SWEEP 期新生块盖当前戳本轮跳过但**留在 large_list**，used 200KB→10.7MB、链表涨到数千节点；每周期仍要在锁内按 64 节点/批重走全部跳过节点 → 批数/yield/争用窗口随浮垃圾线性放大。
4. **抢核是叠加因素非主因**：taskset 单核 cms 70ms vs stw 10ms（7×，yield+护送在共享核上恶化）；22 核不限核仍 2×（锁护送与核数无关）；P=4 仍 1.39×（单 mutator 任务，护送依旧）。

</details>

<details>
<summary><b>🧪 判别实验（证明回归非 cms 本征）</b></summary>

同型 churn 负载改走 **span 路径**（50 轮 × 2000 次拼接，串长 ≤2000 ≤ GC_SMALL_MAX，总 churn 100MB，输出 100000 三方一致）：

| 变体 | stw | cms | Go | cms/stw |
|---|---|---|---|---|
| 原 str_concat（99% 大块路径） | 14.1 | 28.2 | 15.8 | 0.50×（慢 2×） |
| span 路径变体（同型 churn） | 30.6 | **24.5** | 16.2 | **1.25× 反超** |

> 口径注：原行为纯计算（扣 noop），变体行为全程墙钟均值（含启动）——各行内部 cms/stw 比值同口径可比，跨行绝对值不可比。

变体周期数相同（14/14），cms used 恒 ~400KB 无浮垃圾膨胀。**结论：把串分配从大块路径挪回 span 路径，回归即消失并转为收益**——慢的是大块路径协议被高频小串打穿，不是并发 GC 本身。

</details>

<details>
<summary><b>🔬 真单核对照（反证「单 P 不需要 cms」）</b></summary>

taskset -c 2 单核、hyperfine 同调用交错：alloc_obj stw 86.0 / cms **66.8ms（1.29× 仍胜）**；span churn 变体 stw 27.6 / cms **24.3ms（1.13× 仍胜）**。cms 单 P 收益不依赖跨核重叠：单核 alloc_obj cms 仅 **2 周期**（major=live-based 晚触发）vs stw **6 周期**早触发小堆全走，更少更大的周期 + take 式清扫 + 时间片交错已足够兑现。**单核唯一灾难场景仍是大块路径（str_concat 7×）**——与本单同源，与 P 数无关。

</details>

<details>
<summary><b>🔗 证据链与关联</b></summary>

- 报告：`docs/koala_co_perf.md` §16.4（机制 + 判别实验 + 单核对照）、§16.5 结论第 3/5 点。
- 数据留档：`test/test-bench/gc/results-coperf-cms.md` §3（str_concat 归因）、§4 结论第 3 点。
- 原始数据：`/tmp/coperf/{sc_p*,str_span.*,stats_span_*,core1_*}`（strace/taskset/hyperfine）。
- 代码：`gc_alloc_block`（gc_cms.c:473，分流 493 / 大块挂链 519-562）、`gc_co_sweep_large`（批 GC_LARGE_BATCH=8 / GC_LARGE_SCAN=64 + sched_yield）、`gc_size_class`（gcspan.c，尺寸类上限 2048→class 31，GC_NUM_CLASSES=32）。
- 关联：gh-153（已修复归档，map 系 STW 握手停顿，同属 cms 时延/吞吐优化但不同路径）；gh-152（决策 B 全类型 cms 验收放开，本单是其「已知取舍」的消除项）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 候选方案（未实施，择一或组合）</b></summary>

1. **串/bytes 走 span 尺寸类（首选，判别实验已验证方向）**：提高 `GC_SMALL_MAX` 或为 bytes 增专用尺寸类，使高频小串（≤某阈值，如 4KB/8KB）落 per-P span 无锁快路径，消除每串 gc.lock 挂链与 large_list 膨胀。需权衡：尺寸类上限/碎片（当前 32 类上限 2048）、span 尺寸与 arena 布局、bytes 为 NOSCAN 的标记豁免。
2. **大块出生改 per-P 链 / 无锁挂接**：大块分配不再抢全局 gc.lock 挂链，改 per-P 出生链或无锁 push，清扫时再归并；降低 mutator 与清扫批的锁争用。
3. **清扫批自适应 yield**：`gc_co_sweep_large` 仅在检测到争用时 `sched_yield`，空闲时连续推进，减少无谓让出与护送窗口。

> 方向 1 直接消除错配（判别实验证明改 span 路径即反超），预期收益最大；2/3 为大块路径本身的协议优化，惠及真正的大对象高频场景。实施前需评审尺寸类调整对现有 span/arena 与所有小对象分配的影响。

</details>
<details>
<summary><b>📌 验证计划与风险</b></summary>

- **吞吐验收**：str_concat 单 P/多 P cms≥stw（目标反超，对齐 span 变体 1.25×）；span 变体与 alloc_obj/alloc_mt/map 系不退化；纯计算负载不受影响。
- **正确性门槛**：三套 gate（debug/release/asan）全绿、cms≡stw 输出逐位一致、压力门槛 `test/stress/gc_cms_stress.sh` 0 失败、0 ASan 报告。
- **停顿复测**：str_concat 停顿矩阵不退化（现 cms pause_max 0.086ms 已优于 stw 0.334ms）。
- **风险**：尺寸类调整影响 span/arena 布局与所有小对象分配路径，需白盒（test_gc_span/test_gc_cms）+ 全量回归覆盖；提高阈值可能增内部碎片（大尺寸类向上取整），需权衡内存。
- 纯运行时 GC 优化，不涉及编译器/语言语义。

</details>

<details>
<summary><b>✅ 实施与验证（2026-12-24，已修复）</b></summary>

**三处改动（组合①+②+③）**：

1. **① 串/bytes 走 span 尺寸类（首选，消除错配）**：`gcspan.h` `GC_SMALL_MAX` 2048→**21760**、`GC_NUM_CLASSES` 32→**186**；`gcspan.c` 尺寸类循环 `640..21760 step 128`。21760 是保持「每 64KB span ≥3 槽」的最大 128 对齐类（最坏尾部碎片 ~25%，str_concat ~8%），且 186 类仍在 `GCSpan.sizeclass` 的 `uint8_t` 内。`gc_span_alloc_slot` 本就 `memset` 槽位 ⇒ 大块（calloc）路径的零填充 nil 语义在新范围内成立，`dictmap.c`/`listobj.c` 无需补偿。`gc_size_class` 公式不变。
2. **② 大块出生 per-P 无锁挂链**：`gc.h` `MCache.large_births`；`gc_alloc_block` 中常规大块（`age!=255 && list==&gc.large_list && ts->p`）改挂 P 私有出生链、**不抢 gc.lock**（perm/root/无 P 线程仍走全局锁路径）；`gc_flush_mcaches` 在**每个 STW 点、任何堆遍历前**把各 P 出生链归并进 `gc.large_list`（锁内 pop/push，因 `list_move` 断言目标空）；5 处 STW 断言点补 `ASSERT(list_empty(&mc->large_births))`。`gc_co_sweep_large` 的 `sched_yield` 稀释为每 8 批一次（`batches & 7`）。
3. **③ 空 span 保留阈值随堆上限缩放（复测中发现的二次回归修复）**：`gc_post_collect` 的保留 floor 由固定 4MB 改为 `max(4MB, max_size/16)`。①把高 churn 串全挪进 span 后，存活集极小⇒live-based trigger 极小⇒每周期把空 span `MADV_DONTNEED`、下周期复用再 fault，引发**页错误风暴**（madvise 1899 次、system 32–39ms、绝对时间反涨到 stw 44 / cms 50ms）。floor 随 `max_size` 缩放后，1G 默认堆保留 64MB 热 span（madvise 1899→7），小堆（压力测试 512K–2M）维持 4MB floor、行为不变。

**残余差距诊断（②后、①前）**：futex 栈聚合显示争用从 gc.lock 转移到 **glibc malloc arena**（GC 线程跨线程 free：`_int_free` 1640 + mutator `gc_alloc_block→calloc` `lll_lock_wait` 1278）；jemalloc `LD_PRELOAD` 更差（75.6ms）；跳过 libc free 两模式均 ~78ms（system 63ms，非复用块的页错误）⇒ ①直接消除 libc malloc 路径是正解。

**复测（release JIT，hyperfine -w5 -r60，noop 6.3ms）**：

| 场景 | stw | cms | cms/stw |
|---|---|---|---|
| str_concat 单 P（墙钟） | 20.9±4.3 | **20.3±4.4** | **1.03× 反超** |
| str_concat 4P（墙钟） | 21.7±4.1 | **21.5±3.7** | 1.01× 反超 |

GC stats（cms 单 P）：22 周期、GC 线程累计 **2.43ms**（原 23.2 → ②6.8 → ①+③2.43）、单周期 0.081ms；strace futex **292**（原 16405）、yield 440（原 2166）、madvise 7。stw 绝对值未回归（≈原 18–21ms）。

**门槛全绿**：7 基准（alloc_obj/alloc_list/map_ops/map_fill/map_del/str_concat/alloc_mt）4P release cms≡stw **逐位一致**（哨兵 499999500000/1999999000000/499999500000/1000000/0/20000/1000012000000）；三套 gate（debug/release/asan）lit **745/0/1** + C **18/18·18/18·17/17**、**0 ASan/LSan 报告**；压力 `gc_cms_stress.sh` debug **0/60+0/30**、asan **0/480+0/240**（40 次达门槛）；基准矩阵 A1/A2 停顿 cms 低一个数量级、C 吞吐 cms≡stw 相当或更优、f1/f2 仅大存活集压力回退（固有）。白盒 test_gc 43/43、test_gc_span 30/30、test_gc_cms 189/189、test_gcwb 27/27、test_gc_shadowstack 9/9。

**测试同步**：`test_gc_span` 边界（2049→class 32、21760→185、21761→−1）；`test_gc_cms` `test_co_sweep_large`/`_batch` 补 `gc_flush_mcaches` 前置 + CO_SWEEP 出生留在 `mc.large_births` 断言 + 二次 flush 验证归并出生被跳过；`test_gc` max OOM 两例改用 `GC_SMALL_MAX+1`（大块路径分配前 OOM 门本意；小块路径单次分配按 refill 结算判定，不立即 panic，属设计内近似）。

**留档**：`/tmp/gh155/{final_p1,final_p4,final_noop}.json`、`final_stats.txt`、`bench/results.md`、`stress_{debug,asan}.log`、`{debug,release,asan}_full.log`、`c_*_{stw,cms}.txt`。

</details>