# 164. GC STW 停顿削减：分阶段统计 / 触发策略 / lazy sweep / 并行标记 / 分代

← 返回 [问题列表](issues.summary.md)

- [x] 分析完成（2026-12-18）：对照 `docs/koala_co_perf.md` §12/§14/§15 与 `src/runtime/gc.c`，定位 6 项瓶颈并给出 A–F 六个方案与推进步骤（见下）
- [x] 补充分析①（2026-12-18）：A–F 方案兼容性——可全部叠加、无互斥；共享结构协调点与依赖顺序（D 须先于 E/F），见「方案兼容性分析」
- [x] 补充分析②（2026-12-18）：三代划分 young/old/perm 可行（perm 现成）；young 复制回收受非精确根所阻，给出 R1/R2/R3 三条路线并推荐 R1 先行，见「三代划分与 young 复制回收」
- [x] 步骤 1（方案 A）已实施（2026-12-18）：`GCCycleStats` 拆 roots/scan/sweep 三段耗时，`GCStats` 累计四项总和，`gc.get_stats()` 暴露累计键；§15 六用例 + alloc_mt 实测完成，结论：**sweep 是垃圾密集负载大头（60–90%），scan 是保留型大头，roots 可忽略，map 系 GC=0**，见「步骤 1 实测数据」
- [x] 步骤 2（方案 B/C）已实施（2026-12-18）：`KOALA_GC_PERCENT`（0–10000，默认 100=2× 存活）+ 单 P 本线程直接回收（M 与 P 一一对应，调用者即唯一 mutator；同日修订：删除 collecting/ticket，修复 ASAN 死锁，见 🐛/🕳️ 两节）；三套回归全过；§15 全套 + alloc_mt 同会话 hyperfine 实测：pct=400 时 alloc_obj 纯计算 59→44 ms、反超 Go 1.56×（RSS +15%），垃圾密集/map 系无影响，见「步骤 2 实施与实测」
- [ ] 步骤 3（方案 D）：lazy sweep（清扫推迟到 refill 按需做）
- [ ] 步骤 4（方案 F）：分代（复用 age/age_threshold）+ 写屏障，先出独立设计文档
- [ ] 步骤 5（方案 E）：STW 内多线程并行标记（复用 `WSDeque` work-stealing）；垃圾密集负载 scan≈0，仅多 P 保留型需要时再做
- [x] 确认项已关闭（2026-12-18）：已按步骤 1 → 步骤 2 执行完毕；推进顺序由实测数据定为 D → F → E，下一步为步骤 3（D）

---

### 详细描述

<details>
<summary><b>📌 背景与现状</b></summary>

- 来源：`docs/koala_co_perf.md` 与 Go 对比的用例中，部分负载 GC 时间占比很大（issue-145「STW 修正」实测 alloc_obj 停顿 42–49 ms，约 25% 墙钟；alloc_list ~6 ms）。§14.2 明确「瓶颈在全局 GC STW 停顿与内存带宽」，§15.3 结论「后续杠杆不变：GC STW 停顿（issue-149/145）」。
- 当前 GC（`src/runtime/gc.c`）：多 mutator、**全 STW** 三色标记清扫，单个 GC 线程执行整个回收周期；触发方式为分配触发（自动）+ `gc_collect()`（手动），二者走同一条路径。
- 已落地的优化：span+bump 分配器（issue-149，§14）、NOSCAN 标量类直接标黑 + arena 透明大页（§15）。alloc_obj 纯计算已追平 Go（63 vs 63 ms）；剩余差距集中在 alloc_list（Go 2.55×）与 map_ops（Go 1.22×），以及多 P 时的 STW 扩展性。
- **已占位但未启用的机制**（本次分析发现）：
  1. `GCHeader.age` 存活一次 +1（封顶 254），`gc.age_threshold` 恒为 255 —— 分代的字段与阈值判断都在，但从未启用；
  2. 灰色队列 `gray_dq` 是 `WSDeque`（work-stealing deque），但 `gc_scan` 只在 GC 线程单线程消费，并行能力闲置。

</details>

<details>
<summary><b>🔄 当前回收流程（A/B/C 落地后刷新，2026-12-18）</b></summary>

```
分配触发（gc_refill：used ≥ trigger；大对象路径：used + total > trigger）或手动 gc.collect()
  → gc_collect() 分流：
      单 P（kl_p_count()==1）：调用者即唯一 mutator（M 与 P 一一对应），
          本线程直接 _do_collect()——不取 gc.lock、不走 ticket、无 STW 握手
      多 P：ticket = ++requests，cond_signal 唤醒 GC 线程，
          调用者进 safepoint，在 done_cond 上等 done ≥ ticket
  → GC 线程（仅多 P 会被触发）：
      gc_stop_world()：active=1 + poll page mprotect(PROT_NONE)，SIGSEGV 即 safepoint
      gc_wait_stopped()：futex 等全部 P 停下
      _do_collect()
      gc_start_world()：恢复 poll page + futex 唤醒；done = target，broadcast
  → _do_collect()（两条路径共用；A：roots/scan/sweep 三段计时并累计）：
      gc_flush_mcaches()   收回各 P 持有的 span、结算本地计数
      gc_mark_roots()      root_list + 各 G 栈（kl_p_mark）
      gc_scan()            单线程消费 gray_dq，逐对象调 tp->_mark
      gc_sweep()           遍历全部 span（partial→full）+ large_list，白→free、黑→白且 age+1
      trigger = clamp(live + live/100×percent, gc_min_trigger(), max_size)   （B）
          live = alive_size + old_size；gc_min_trigger() = max(8MB, 2MB×P)
      gc_span_release_empty()  归还超出 max(trigger/4, 4MB) 的空 span
```

- **多 P 的 STW 时长 = 标记 + 清扫**，两者都与堆大小成正比；单 P 无 STW 握手，但回收仍是同步的全堆标记清扫。无写屏障、无并发标记、无 lazy sweep（D/E/F 未做）。
- GC 线程唤醒谓词 `done != requests` 只会被多 P 请求触发（单 P 路径不碰 requests/done）——初版复用 ticket 曾致 ASAN 死锁，教训见 🐛 节。

</details>

<details>
<summary><b>🧭 实现线快照（截至 2026-12-18：A/B/C 已落地，D/E/F 未动）</b></summary>

| 项 | 代码位置 | 状态 |
|---|---|---|
| A 三段统计 | `gc.h`：`GCCycleStats`/`GCStats` 的 `roots_ms/scan_ms/sweep_ms`；`gc.c` `_do_collect` 三段计时并累计；`src/modules/gc.c`：`KOALA_GC_DEBUG=stats` 输出与 `gc.get_stats()` 累计键；`test_std_gc.kl`/`__gc__.kl` 同步 | ✅ |
| B 可调触发 | `gc.c`：`gc.percent`（`gc_init` 解析 `KOALA_GC_PERCENT`，0–10000，默认 100，非法 panic）；`_do_collect` 末尾 `next = live + live/100*percent`（先除防溢出），夹在 [`gc_min_trigger()`, `max_size`]；`docs/koala_gc_alloc.md` §10 | ✅ |
| C 单 P 内联回收 | `gc.c` `gc_collect`：单 P 直接 `_do_collect()`（不取锁、不走 ticket）；多 P 原 ticket/cond 协议不变；`collecting`/`_single_p_do_collect` 已删除；`gc.h` 注明 API 约束 | ✅ |
| GC 线程 | `gc_thread_main`：谓词 `done != requests`（仅多 P 请求可触发）→ STW → `_do_collect` → `done = target` broadcast；`gc_stop` 置 quit 退出，恒可达 | ✅ |
| 测试覆盖 | `test_gc.c`：`test_thread` + `run_trigger`（单 P 手动/分配触发均在调用线程回收）、`test_concurrent`（多 P 4 collector 各占一 P，请求经 GC 线程合并）、`test_safepoint`/`test_blocking_call`；ASAN 竞态复测 shadowstack×300、test_gc×50 零挂死 | ✅ |
| D lazy sweep / E 并行标记 / F 分代 | — | 未动；顺序 D → F → E（步骤 1 数据定的优先级） |

- **API 约束**（`gc.h`）：单 P 模式不支持无 P 线程并发调用 `gc_collect`；将来若开放宿主 native 线程直调，内联路径须先加「调用者拥有该 P」检查，无 P 调用者走 GC 线程 STW 路径（见 🕳️ 节）。
- 实施过程、实测数据与教训：见「步骤 1 实测数据」「步骤 2 实施与实测」及 🐛/🕳️/✅ 三节。

</details>

<details>
<summary><b>🔍 瓶颈定位（按影响排序）</b></summary>

| # | 瓶颈 | 原因 | 受影响用例 |
|---|---|---|---|
| 1 | **每轮全堆重标记** | 每次 GC 重新标记全部存活对象；保留型负载下 次数×存活量 ≈ 平方级 | alloc_obj、alloc_list（对象全部保留） |
| 2 | **单线程标记** | `gc_scan` 一个线程消费全部灰色对象，其余 P 停着干等 | 多 P、引用密集负载 |
| 3 | **清扫在 STW 内** | `gc_sweep` 遍历所有 span + large_list，耗时 ∝ 堆大小 | 所有用例 |
| 4 | ~~触发点固定~~（B 已解决） | 8MB 起步、×2 增长写死，堆小时 GC 次数偏多 | 短命基准 |
| 5 | ~~单 P 仍切 GC 线程~~（C 已解决） | 1 P 时唤醒/等待各一次上下文切换 | GC 频繁时才可见 |
| 6 | 标记热路径间接调用 | 普通对象逐个走 `tp->_mark` 函数指针 | alloc_list 等节点含引用字段的负载 |

</details>

---

### 修复方案

<details>
<summary><b>🅰️ 方案 A：先量化瓶颈（必须先做，无风险）</b></summary>

- 对差距最大的用例开 `KOALA_CO_STATS` / gc hook，记录：GC 次数、每轮**标记耗时 / 清扫耗时**（分开）、`scanned` 数、存活字节。
- 目的：确认是瓶颈 1（次数多）还是瓶颈 2/3（单轮长），决定后续投入方向。
- 改动点：`gc_do_collect` 内在 `gc_scan` / `gc_sweep` 前后分别计时，写入 `GCCycleStats`（目前只有总 `elapsed_ms`）。
- 涉及文件：`src/runtime/gc.c`、`include/runtime/gc.h`。

</details>

<details>
<summary><b>🅱️ 方案 B：可调触发策略（改动小，收益直接）</b></summary>

- 新增 `KOALA_GC_PERCENT` 环境变量（类似 Go GOGC），替换写死的 ×2 增长系数。
- 起始触发点可配置；或停顿占比高时自适应调大系数。
- 涉及：`gc.c` 的 `gc_min_trigger` / `gc_do_collect`。
- 代价：峰值内存升高，须与 RSS 一起测。

</details>

<details>
<summary><b>🅲 方案 C：单 P 时本线程直接回收（改动小）</b></summary>

- `kl_p_count() == 1` 时 `gc_collect` 不经 GC 线程，直接在当前线程跑 `gc_do_collect`（此时调用者即唯一 mutator，天然满足 STW 语义）。
- 预计收益：几十 µs × GC 次数，顺手可做。
- ~~注意：手动 `gc_collect` 的 ticket/done 协议要兼容（本线程路径直接置 done）~~ **实施结果**：单 P 路径完全不碰 ticket/done（只留给多 P）；初版「直接置 done」的做法让 GC 线程误认领内联请求致 ASAN 死锁，已废弃，见 🐛 节与 🧭 实现线。

</details>

<details>
<summary><b>🅳 方案 D：lazy sweep（中等改动）</b></summary>

- STW 只做标记；各 span 标记为「未清扫」，mutator 在 `gc_refill` 领取 span 时再清扫该 span，成本摊到分配路径，停顿只剩标记。
- span 已按 central 分组，改造基础具备。
- 需处理：
  1. 用**标记轮次（epoch）**替代「sweep 时黑→白重置」，否则下一轮白/黑判定错乱；
  2. `used_size` / `nr_normal` 统计口径改造（不能再在 sweep 末尾一次性重算）；
  3. large_list 可继续 STW 内清扫或交后台。
- 风险中等：需 ASan 全量回归 + `test/test-c/test_gc.c` 补用例。

</details>

<details>
<summary><b>🅴 方案 E：STW 内并行标记（中等改动）</b></summary>

- STW 期间让停住的 mutator 线程（或若干 GC worker）从 `gray_dq` 互相偷任务并行标记——`WSDeque` 本就为 work-stealing 设计。
- 标记颜色改 CAS（原子比较交换）；每 worker 本地 deque；终止判定须所有 worker 队列皆空。
- 收益面向多 P、引用密集负载；**对 `KOALA_THREADS=1` 单线程基准无帮助**。

</details>

<details>
<summary><b>🅵 方案 F：分代 + 写屏障（收益最大，改动最大）</b></summary>

- 复用现成 `age` / `age_threshold`：minor GC 只标记清扫年轻对象（age < N），老年不扫，直接消掉瓶颈 1。
- **前提是写屏障**：老年对象写入年轻引用时须登记 remembered set / card table，否则年轻对象被误回收。
- 写屏障覆盖面 = 全部写引用点：解释器字段/数组写、JIT 生成代码、全部 native 对象（list/dict/collections……）——改动量与风险最大的部分。
- 最大受益场景：alloc_list 这类「大量存活 + 持续分配」，正是当前对 Go 差距最大的用例（2.55×）。
- 建议先出独立设计文档（`docs/`）再实施。

</details>

<details>
<summary><b>🧩 方案兼容性分析（2026-12-18 讨论①）</b></summary>

**结论：A–F 可以全部同时支持，没有互斥关系**，作用在 GC 不同环节，可叠加（Go/JVM/V8 均为组合式）。但 D/E/F 共用对象头（color/age）等结构，须按依赖顺序设计。

各方案改动的环节与共享结构：

| 方案 | 改的环节 | 改了哪些共享结构 |
|---|---|---|
| A 分阶段统计 | 观测 | `GCCycleStats`，只新增字段 |
| B GC_PERCENT | 何时触发 GC | `trigger` 的计算公式 |
| C 单 P 直接回收 | 在哪个线程回收 | `gc_collect` 入口分流（ticket/done 仅多 P 使用，未改动） |
| D lazy sweep | 何时清扫 | **对象头颜色含义**、`used_size` 统计方式 |
| E 并行标记 | 由谁标记 | **颜色改原子操作**、`gray_dq` 改每线程各一个 |
| F 分代 + 写屏障 | 标记哪些对象 | **对象头 `age`**、新增记忆集、所有写引用点 |

A/B/C 与其余方案基本互不影响；D/E/F 都要改对象头，是协调重点。

组合协调点：

| 组合 | 能否共存 | 注意点 |
|---|---|---|
| B + D | ✅ | lazy sweep 后标记结束时不知「清扫后剩多少字节」；改为**标记过程中累计存活字节**算 trigger（Go 即此法） |
| B + F | ✅ | 拆两个触发条件：minor 按年轻代大小、major 按 PERCENT |
| C + E | ✅ | 1 P 时 E 退化为单线程标记，C 路径不受影响；多 P 走 GC 线程 + 并行标记 |
| D + E | ✅ | 标记并行、清扫推迟，时间上不重叠；E 的存活字节统计每 worker 各自计数后汇总 |
| D + F | ✅，**有依赖** | ① `age+1` 现在在清扫时做，lazy sweep 会推迟它：下一轮 minor 开始前必须先扫完上一轮未清扫的 span（Go 同样约束）② D 的 epoch 与 F 的老年代粘性标记统一设计：老对象保持已标记，不逐轮重置 |
| E + F | ✅ | 记忆集作为根参与并行标记；写屏障只在 mutator 运行时生效（STW 期间不触发），与并行标记无冲突 |
| C + D / F | ✅ | 互不影响 |

依赖顺序（**D 必须先于 E 和 F**：D 定义颜色/轮次含义，E 的 CAS 与 F 的粘性标记都依赖它；反序则 E/F 标记逻辑要重写）：

```
A ──→ B（F 落地后拆 minor/major 两套参数）
A ──→ C
A ──→ D（定下 epoch 与颜色含义）──→ E（颜色改 CAS）
                              └──→ F（复用 epoch 做粘性标记）
E 与 F 互不依赖，按目标定先后：多 P 吞吐优先先 E，单线程 alloc_list 优先先 F
```

真正互斥的只有**方案内部的实现选择**：F 的记忆集选卡表 vs 逐对象 remembered set 二选一；D 的按需清扫 vs 后台线程清扫二选一（可组合但无必要）。已排除的并发标记、移动式回收不在六方案内（移动式的前提约束见下一块）。

</details>

<details>
<summary><b>🧬 三代划分与 young 复制回收（2026-12-18 讨论②）</b></summary>

**结论：young / old / perm 三代可行，perm 基本现成；young 用复制回收在当前运行时下风险很高，建议先做不移动的 young（R1），复制作为后续可选项（R2），前提是治理好 GC 根。**

三代划分：

| 代 | 现在有什么 | 还要加什么 |
|---|---|---|
| **perm** | 已有：`perm_list` / `root_list`，`gc_alloc_perm` 分配的对象永不清扫，`root_list` 每轮当根标记 | 基本不用改；**写屏障须覆盖 perm 对象**（perm 写入年轻引用要登记，否则年轻对象被误回收） |
| **old** | 只有字段：`age` 每存活一次 +1（封顶 254），`age_threshold` 恒 255 未启用 | `age ≥ N` 判定晋升 + 写屏障 + 记忆集 |
| **young** | 现在所有对象都是 young | minor 只标记清扫 young |

回收分两种：**minor** = 根 + 记忆集 → 只标记清扫 young；**major** = 全堆（现行为）。perm 来源 = 显式 `gc_alloc_perm` + 模块/类型元数据；**old 不应自动晋升为 perm**，否则失去「永不回收」的确定性。

young 复制回收的主要障碍（前提：GC 能找到并改写指向被移动对象的**每一个**指针，当前做不到）：

1. **native C 代码直接持有 `Object*`**：`ShadowStack` 只登记部分 native 局部变量地址；未登记的临时变量、调用过程中参数里的指针不在范围内，移动即悬空。
2. **JIT 代码**：寄存器 / spill 槽可能缓存对象指针，需完整 stack map 才能改写，目前没有。
3. **native 容器内部结构**：dictmap entry 是 malloc 非 GC 对象；list backing 数组存指针；各类型 `_mark` 只负责「标记」不负责「更新地址」，需改造（native 代码约 22 处 `gc_mark` 调用、12 个文件实现 `_mark`）。
4. **依赖对象地址的地方**：按地址 hash / 地址作 id / 地址交外部 C 库，移动后行为错误；粗查未见明显按地址 hash，但未穷尽审计。
5. **span 分配器定位**：span+bump 本为不移动对象设计；young 改复制等于再加一套 nursery 分配器。

三条路线：

| 路线 | 做法 | 优点 | 代价 |
|---|---|---|---|
| **R1 不移动分代（推荐先做）** | age 区分 young/old，对象不移动；young 单独分配 span，minor 只遍历 young span | 复用现有 span/epoch/写屏障设计；不需要精确根 | 无复制的紧凑与局部性收益；young 清扫成本 ∝ young span 数 |
| **R2 带钉住的复制（mostly-copying，Bartlett 式）** | young 可移动；被 C 栈/寄存器/ShadowStack 等「无法确认是否为指针」的根引用到的对象原地钉住 | 大部分 young 享受复制 + bump 分配 | 需保守扫描 C 栈与寄存器、全部 `_mark` 支持更新地址，复杂度高 |
| **R3 Immix 式（行/块组织，按需复制）** | 默认原地标记，碎片多时疏散「可移动的」对象 | 兼顾不移动与整理碎片 | 实现量最大 |

建议：先按 R1 做三代（perm 已有，加 old/young + 写屏障）；R1 数据出来后若 young 清扫仍是瓶颈再评估 R2。与推进顺序 D（lazy sweep + epoch）→ F 兼容；「曾否决」中的移动式回收在 R2/R3 前提下（根治理完成）可重新评估。

</details>

<details>
<summary><b>🚫 曾否决 / 暂不做</b></summary>

- **并发标记**（Go 式标记与 mutator 并行）：需三色不变式 + 写屏障 + mutator assist + JIT 栈处理，复杂度远超 F；对单线程纯计算基准吞吐可能反降。
- **移动式 / 压缩式回收**：`ShadowStack` 与 native 代码直接持有 `Object*`，当前不可移动；根治理完成后可按「三代划分与 young 复制回收」的 R2/R3 重新评估。

</details>

<details>
<summary><b>📊 步骤 1 实测数据（2026-12-18，方案 A 已实施）</b></summary>

**改动**（4 文件 + 1 测试期望 + 1 文档注释）：

- `include/runtime/gc.h`：`GCCycleStats` 增 `roots_ms` / `scan_ms` / `sweep_ms`；`GCStats` 增 `elapsed_ms` / `roots_ms` / `scan_ms` / `sweep_ms` 累计和。
- `src/runtime/gc.c`：`gc_do_collect` 三阶段分别计时并累计。
- `src/modules/gc.c`：`KOALA_GC_DEBUG=stats` 每轮输出 `(roots R, scan C, sweep W), total T ms`；`gc.get_stats()` 增 4 个累计毫秒键。
- `test/test-run/test_std_gc.kl` 期望行、`libs/std/gc/__gc__.kl` 文档注释同步。
- 回归：debug / release / asan 三套全过（lit 702/702，ctest 16/16、15/15）。

**口径**：release JIT，预编译 `.klc`（§15 OPTS），`KOALA_THREADS=1`（alloc_mt 另测 1/2/4/8），`KOALA_GC_DEBUG=stats KOALA_CO_STATS=1`，每配置 3 轮取中位；wall 为全程墙钟（含启动，未扣 noop，含 stats fprintf），与 §15 纯计算口径不可直接比。脚本 `/tmp/issue164-bench.sh`，原始日志 `/tmp/issue164-bench.log`。

| bench | wall (ms) | GC 次数 | GC 总耗时 (ms) | roots | scan | sweep | GC/wall | 末轮存活 |
|---|---|---|---|---|---|---|---|---|
| alloc_obj 1M | 69 | 6 | 20.6 | 0.02 | 11.2 | 9.3 | **30%** | 916k 对象 / 72MB |
| alloc_list 2M | 57 | 5 | 6.5 | 0.02 | 5.6 | 0.8 | 11% | 33 块 / 32MB（大数组） |
| map_ops 1M | 158 | **0** | 0 | – | – | – | 0 | – |
| map_fill 1M | 106 | **0** | 0 | – | – | – | 0 | – |
| map_del 1M | 132 | **0** | 0 | – | – | – | 0 | – |
| str_concat 20000 | 21 | 24 | 1.7 | 0.01 | 0.03 | 1.5 | 8% | 34 块 / 46KB |
| alloc_mt th=1 | 109 | 31 | 23.5 | 0.06 | 0.09 | **15.5** | 22% | 42 块 / 30KB |
| alloc_mt th=2 | 86 | 36 | 24.9 | 0.05 | 0.09 | **17.8** | 29% | 同上 |
| alloc_mt th=4 | 63 | 41 | 20.4 | 0.04 | 0.09 | **14.0** | 32% | 同上 |
| alloc_mt th=8 | 76 | 27 | 34.2 | 0.05 | 0.10 | **20.7** | **45%** | 同上 |

**结论（修正优先级）**：

1. **roots 全程可忽略**（各负载累计 < 0.1 ms）：瓶颈表第 6 项与根扫描不是问题。
2. **垃圾密集负载 sweep 占 GC 的 60–90%**（alloc_mt、str_concat），scan 几乎为 0（NOSCAN 生效，末轮 scanned 仅 22–30）→ **D（lazy sweep）是最大杠杆**；E（并行标记）对这类负载几乎无收益，优先级下调。
3. **保留型 alloc_obj：scan ≈ sweep ≈ 各半**，6 轮全堆重标记（末轮 916k 存活对象逐个 gc_mark + 全 span 清扫）→ F（分代）消 scan、D 消 sweep，两者叠加才能把 30% 的 GC 占比压下去。alloc_list 的 scan 主导（大 VALUES 数组逐槽标记），F 有效。
4. **map 系三用例 GC 次数 = 0**：dict entry 走 malloc、键值不产生 GC 压力，对 Go 的差距与 GC 无关，GC 优化不要指望改善 map 系。
5. **alloc_mt 的 STW 扩展性瓶颈在单线程 sweep**：th=8 时 GC 总耗时反升（23→34 ms，占 wall 45%），每轮 freed 16MB 全由 GC 线程独自清扫；sweep 并行化或 lazy sweep 比 E 更对症。
6. str_concat 24 次 GC 但单次 ~0.07 ms：C（单 P 直接回收）与 B（触发调参）收益有限，优先级再降。
7. 口径注意：本会话 alloc_mt wall（109/86/63/76）高于 §14.2（75/64/52/49），含 stats 输出与会话漂移，归因以后续同会话配对 A/B 为准。

**修正后的推进顺序**：D（lazy sweep，先定 epoch）→ F（分代，保留型）→ E（仅多 P 保留型需要时）；B/C 降为顺手项。

</details>

<details>
<summary><b>📊 步骤 2（B/C）实施与实测（2026-12-18）</b></summary>

**改动**：

- **B**：`gc.c` 增 `gc.percent`（`KOALA_GC_PERCENT`，默认 100，范围 0–10000，非法 panic）；`gc_do_collect` 触发点改为 `live + live/100*percent`（先除防溢出），仍受 `gc_min_trigger` 下限与 `max_size` 上限约束。`gc.h` 注释、`docs/koala_gc_alloc.md` §10 同步。
- **C**：`gc_collect` 在 `kl_p_count()==1` 时不经 GC 线程，调用线程直接回收；多 P 路径原样。2026-12-18 重构：`gc_do_collect` 更名 `_do_collect`。**同日修订**（详见 🐛/🕳️ 两节）：初版曾加 `gc.collecting` 标志串行化"并发调用者"并复用 ticket/done，但经质疑核实——运行时 M 与 P 一一对应（`co_m.c`：one per P，无 handoff），单 P 下不存在并发调用者，`test_concurrent` 的"单 P 4 线程"是测试桩伪造 P 归属造出的假象；且复用 requests/done 会让 GC 线程误认领内联请求，造成 ASAN 死锁。**最终版**：单 P 分支直接 `_do_collect()`，不碰 requests/done、不取 gc.lock；`collecting` 与 `_single_p_do_collect` 已删除；「不支持无 P 线程并发调用」写入 `gc.h` 注释作为 API 约束。
- 测试适配：`test_thread` 期望反转（单 P 回收在调用线程）；`run_trigger` 增加 hook 断言「分配触发的回收也在调用线程」；`test_concurrent` 改为多 P（4 个 collector 各拥有一个 P，结束后进 safepoint 在 barrier 上等齐，保证 GC 线程总能等到 nmutators 个 stopped）；多 P 走 GC 线程另由 `test_safepoint`/`test_blocking_call` 覆盖。
- 回归：debug / release / asan 三套全过（lit 702/702，ctest 16/16、15/15）。

**实测**（按 `koala_co_perf.md` §15.4 口径：§15 全套六项 + §14 alloc_mt，release JIT 全优化预编译 `.klc`，hyperfine `-N --warmup 3 --min-runs 10`，K 默认 / K pct=400 / Go 三命令同会话交错；noop 基线 K 5.5 / Go 1.1 ms；脚本 `/tmp/issue164-bc-full.sh`，日志 `/tmp/issue164-bc-full.log`）：

§15 六项（`KOALA_THREADS=1`，纯计算 = 墙钟 − noop，ms）：

| 基准 | K 默认 pct=100 | K pct=400 | Go AOT | GC 次数 100→400 | GC 总耗时 100→400 (ms) | RSS 100→400 |
|---|---|---|---|---|---|---|
| alloc_obj 1M | 59.2 | **44.2（Koala 1.56×）** | 68.9 | **6→2** | **17.0→2.5** | 86→99 MB（+15%） |
| alloc_list 2M | 48.3 | 45.7 | 20.8 | 5→4 | 3.7→1.6 | 53→54 MB |
| map_ops 1M | 163.8 | 162.6 | 119.4 | 0→0 | — | 不变 |
| map_fill 1M | 89.6 | 91.5 | 86.3 | 0→0 | — | 不变 |
| map_del 1M | 133.9 | 135.9 | 169.5 | 0→0 | — | 不变 |
| str_concat 20000 | 12.2 | 12.8 | 18.4 | 24→24 | 0.69→0.59 | 不变 |

alloc_mt（§14.2 口径，完整墙钟 ms，不扣 noop）：

| threads | K 默认 | K pct=400 | Go | GC 次数 100→400 |
|---|---|---|---|---|
| 1 | 90.3 | 90.2 | 61.7 | 31→31 |
| 2 | 85.7 | 88.7 | 58.1 | 37→38 |
| 4 | 68.6 | 65.4 | 59.8 | 43→39 |
| 8 | 66.7 | 66.6 | 61.7 | 24→25 |

结论：

- **B 收益集中在保留型**：alloc_obj 纯计算 59.2→44.2 ms（−25%），GC 6→2 次、17.0→2.5 ms，**同会话反超 Go（Koala 1.56×）**，代价 RSS +15%；alloc_list 小赚（−2.6 ms）。末轮存活 72MB→20MB（回收次数少、退出时留存也少）。
- **垃圾密集与 map 系不受影响，符合设计**：str_concat / alloc_mt 存活仅几十 KB，触发点恒被 `gc_min_trigger`（max(8MB, 2MB×P)）下限钉住，percent 项不起作用，次数不变；map 系 GC=0。B 只改「存活×系数」项，不动下限。
- alloc_mt th=8 本会话 n=24（步骤 A 会话为 41）：线程调度的会话漂移，跨会话次数不可比；同会话内 100 vs 400 无差异才是结论。
- **C 无开关，无法同会话 A/B**：默认列与步骤 A 会话（wall 69→64.7）的差异含漂移，只能作量级参考；严格归因需用 C 前代码构建基线配对，未做。C 的正确性由 c_gc（单 P 调用线程回收）+ 全套回归覆盖。
- 非法值 `abc` / `10001` / `-1` 均按预期 panic；六项与 alloc_mt 输出与 §12.3 / §14 逐位一致。默认 pct=100 与旧 ×2 行为完全一致，无回归风险。
- 后续进展只更新本页，不再刷新 `issues.summary.md` 索引行（2026-12-18 约定）。

</details>

<details>
<summary><b>🐛 步骤 C 引入死锁：GC 线程误把单 P 内联请求当成自己的任务（2026-12-18，已修复）</b></summary>

**现象**：ASan 回归中 `c_gc_shadowstack` 偶发挂死（复测 25/200 ≈ 12%）。gdb 全线程栈（`/tmp/i164-gdb3-12.log`）：

- 主线程：`gc_fini → gc_stop → pthread_join(gc.thread)`（gc.c:1117）永远等不到 GC 线程退出；
- GC 线程：`gc_thread_main → gc_wait_stopped(n=1) → futex_wait(&gc.nstopped, 0)`（gc.c:907/879/767）——它发起了一轮 STW，等唯一 mutator 进 safepoint，但单 P 内联路径的 mutator 从不进 safepoint → 互等死锁。`gc_stop` 的 quit 信号也救不了它（它不在 cond_wait 里）。

**根因**：`gc_thread_main` 的唤醒谓词是 `gc.done != gc.requests`，而单 P 内联路径在 `++gc.requests` 之后、`gc.done = target` 之前存在「requests > done」窗口（整个 `_do_collect` 期间，毫秒级）。GC 线程启动晚（ASan 下线程启动慢）首次拿锁检查谓词时、或任意虚假唤醒落在该窗口内，就会把内联请求误认为多 P 任务，发起一轮无人应答的 STW。此竞态由步骤 C 引入（此前所有请求都经 GC 线程且调用者会进 safepoint），与本次 `_do_collect` 改名重构无关。

**最小复现**：`build/asan` 下循环跑 `./bin/test_gc_shadowstack`（`ASAN_OPTIONS=detect_leaks=1`），约 1/8 概率挂死；`timeout -s INT 3 gdb -batch -ex run -ex 'thread apply all bt'` 可抓栈。

**修复（2026-12-18 实施）**：比 wakeups 计数更简单的根治——单 P 内联路径**不再触碰 `requests/done`**（不取 gc.lock，直接 `_do_collect()` 后返回），ticket 协议只留给多 P 路径。GC 线程的唤醒谓词 `done != requests` 从此只会被「调用者随后必进 safepoint」的多 P 请求触发，启动窗口与虚假唤醒都不再能误认领；`gc_stop` 的 quit 恒可达。曾建议的 wakeups 计数方案不再需要。

**回归覆盖**：ASAN 下 `test_gc_shadowstack` 循环 300 次（修复前 25/200 挂死）+ `test_gc` 循环 + debug/release/asan 三套全量回归，结果见下方「修复验证」。

</details>

<details>
<summary><b>🕳️ 「单 P 并发调用」复核：M 与 P 一一对应，collecting 无存在必要（2026-12-18，已结论并实施）</b></summary>

**发现过程**：追问「单 P 怎么会并发调用」时发现 `test_gc.c` 的桩失真——`kl_m_current()` 对**任何**调用线程都伪造 `tls.p = &procs[proc_id]`（collector 线程 proc_id 默认 0，等于 4 个线程都"声称拥有 P0"）。`test_concurrent` 的"单 P 4 线程并发"场景是桩造出来的假象，此前据此为 `collecting` 辩护不成立。

**核实结论（真实运行时不存在「4M 1P」）**：

- `co_m.c` 头注释「M: one per P」：`allm[0]` 是主线程，只创建 `n-1` 个 worker pthread，M 数恒等于 P 数（`KOALA_THREADS`）；`co/` 与 `gc.c` 中无 handoff/blocking 机制，没有 Go 那种 M 阻塞交出 P 再起新 M 的路径。
- 运行时另建的 pthread 只有 GC 线程自己（不调 `gc_collect`）；`libs/std` 无线程模块，koala 代码开不了新线程。故 P=1 ⇒ 只有一个线程跑 koala 代码、调 `gc_collect`。
- 「无 P 线程」（`gc_alloc_block` 注释所指）在现有运行时只对应主线程初始化前 / `kl_m_fini` 后（`__ts` 置 NULL）的阶段，此时无并发 mutator，不构成「不停 mutator 就回收」的实际缺陷。**潜在约束**：若将来允许宿主 native 线程直调 C API，内联路径须先加「调用者拥有该 P」的检查，无 P 调用者走 GC 线程 STW 路径。

**处理（随死锁修复一并实施）**：

1. 删除 `gc.collecting` 与 `_single_p_do_collect`：单 P 内联路径直接 `_do_collect()`，不碰 requests/done、不取 gc.lock。
2. 「单 P 模式不支持无 P 线程并发调用」写入 `gc.h` 的 `gc_collect` 注释，作为 API 约束。
3. `test_concurrent` 改为多 P（`nmutators = NCOLLECTORS`，每个 collector 一个 P）：回归本义「并发请求经 GC 线程合并」；collector 结束后 `kl_enter_safepoint()` 再在 barrier 上等齐（ finished 的 mutator 仍计为 stopped，避免 GC 线程等不满 nmutators 而挂死）。
4. 单 P 保留两条覆盖：`test_thread`（手动回收在调用线程）+ `run_trigger`（分配触发的回收也在调用线程，hook 断言）。

**状态**：已结论并实施，验证结果见「修复验证」。

</details>

<details>
<summary><b>✅ 修复验证（2026-12-18）</b></summary>

- **ASAN 竞态复测**：`test_gc_shadowstack` ×300、`test_gc` ×50（`detect_leaks=1`，timeout 兜底）——**0 挂死 0 失败**（修复前 shadowstack 25/200 挂死）。脚本 `/tmp/i164-fix-loop.sh`，日志 `/tmp/i164-fix-loop.log`。
- **全量回归**：debug lit 702/702 + ctest 16/16；release lit 702/702 + ctest 16/16；asan lit 702/702 + ctest 15/15。日志 `/tmp/i164-fix-reg-{debug,release,asan}.log`。
- **改动文件**：`src/runtime/gc.c`（删 `collecting`/`_single_p_do_collect`，单 P 分支直接 `_do_collect()`）、`include/runtime/gc.h`（API 约束注释）、`test/test-c/test_gc.c`（`test_concurrent` 多 P 化 + `run_trigger` 回收线程断言）。
- **性能口径**：最终版单 P 路径比初版更轻（不取 gc.lock、不走 ticket/cond），「步骤 2 实施与实测」的数据基于初版 C，仍为保守上界，未重测。

</details>

<details>
<summary><b>🪜 推进步骤与验证口径</b></summary>

| 步骤 | 内容 | 风险 | 预期 | 状态 |
|---|---|---|---|---|
| 1 | 方案 A：mark/sweep 分开统计，跑 §15 六用例 + alloc_mt | 无 | 明确瓶颈 | ✅ 完成，sweep 是最大头 |
| 2 | 方案 B + C：GC_PERCENT、单 P 直接回收 | 低 | GC 频繁用例立刻改善 | ✅ 完成（含死锁修复），alloc_obj 反超 Go |
| 3 | 方案 D：lazy sweep | 中 | 停顿减去清扫部分 | 下一步 |
| 4 | 方案 F：分代 + 写屏障（先设计文档） | 高 | alloc_list 类有望大幅缩小对 Go 差距 | 排在 D 后 |
| 5 | 方案 E：并行标记 | 中 | 多 P 负载受益 | 最后（垃圾密集负载 scan≈0，收益有限） |

- 每步同会话 before/after 配对 A/B（沿用 §14/§15 口径：release JIT、预编译 .klc、hyperfine 扣 noop），同时测 RSS。
- 每步完成后 debug / asan / release 三套全量回归。
- 推进顺序已按步骤 1 实测数据修正为 **D → F → E**（原 E 在 F 前；垃圾密集负载 scan≈0，E 收益有限，见「步骤 1 实测数据」结论）。

</details>