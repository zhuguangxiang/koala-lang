# gh-146 6.3 Stack/Deque/Queue 元素存储 GC 块化：验收与计数口径测量（§14 第 7 项）

date: 2026-12-23, host: Linux 7.0.0-48-generic（22 核）
bin: build/debug/bin/koala、build/release/bin/koala、build/asan/bin/koala
原始日志: /tmp/gc63_*.log、/tmp/gcq_*.log（易失；关键数值以本文件与设计 §8.5/§10.4/§14 为准）

改动范围（生产代码）：`libs/koala/collections/native/collections/{stackobj,dequeobj,queueobj}.h`、
新增 `collections/gcring.h`、`libs/koala/collections/native/{stackobj,dequeobj,queueobj}.c`。

- **Stack**：`Vector vec` → `TValue *array + capacity + size`。`stack_expand`
  走「`kl_gc_protect` → `gc_alloc_values` → memcpy → `gc_wb_store_ptr`」；
  push 走 `gc_wb_values_store`；pop **不 shade**（整块扫描，残值仍被覆盖）；
  clear 经屏障丢块；`_free` 删除；`_mark` = `gc_mark(array)`。
- **Deque/Queue**：`Ring` → `GcRing`（新增 TValue 专用 GC 环，见下）。
  `__setitem__` 接屏障，clear 丢块，`_free` 删除，`_mark` = `gc_mark(ring.array)`。
- 三者 fmt/`__eq__` 在回调前**复制 TValue**，避免回调期间槽位被并发改写。

`include/common/ring.h`、`include/common/vector.h` **未改动**——sqlite3 等外部
消费者仍用 malloc 版，GC 化只发生在 collections 内部（见「GcRing 取舍」）。

## 验收

| 门 | 结果 |
|---|---|
| debug gate（test-debug.sh） | lit **743 passed / 0 failed / 1 unsupported**；C 18/18 |
| release gate（test-release.sh） | lit **743 / 0 / 1**；C 18/18 |
| asan gate（test-asan.sh，detect_leaks=1） | lit **743 / 0 / 1**；C 17/17 |
| 新回归 lit `test_gc_cms_collections.kl` | 4 RUN（cms/stw × {4,1}P @512K）全过 |
| 新回归 lit `test_gc_cms_linkedlist.kl`（6.4） | 4 RUN 全过 |
| 稳定性复跑（cms@512K，两回归各 4P×20 + 1P×10） | **60 次 0 失败** |
| koala 库自测（wombat test koala） | **118/118**，29 包 |
| 压力 `gc_cms_stress.sh all 40`（5 负载） | debug/release/asan 各 **基线 0/400 + 随机 0/200**，合计 **0/1800** |
| cms ≡ stw | 两回归 4 RUN（cms/stw × {4,1}P）同一组 CHECK 全过；压力哨兵 `collections satb ok` / `linkedlist satb ok` 逐次校验 |

注：asan gate 首轮曾在 `test_gc_cms_exit_inflight.kl` 上 2/2 次
heap-use-after-free，根因是 `koala_finalize` 的**存量拆除顺序缺陷**
（`kl_fini_static_types()` 排在 `gc_quiesce()` 之前），与本轮容器改动无关
（该负载只用 class+list，不加载 collections）。已按 `origin/cms` 分支的顺序
把 `gc_quiesce()` 前置到函数首行修正，三套 gate 随之全绿。详见
`results-6.4.md` 末节与 `issues/done/issue-gh-146.md`。

## 屏障写点

| 写点 | 原语 | 理由 |
|---|---|---|
| `stack_expand` / `gcring_expand` 发布新块 | `gc_wb_store_ptr(owner, &array, new)` | C3：owner 非黑时 shade 旧块，旧块本轮不 free |
| 拷入新块 | **无屏障** | §4.1：CO_MARK 期新块生而为黑（black-new），拷贝无需 shade |
| push / `gcring_push_back/front` | `gc_wb_values_store(array, &slot, v)` | C2：槽位复用，覆盖前 shade 旧值 |
| `__setitem__` | `gc_wb_values_store` | 同上 |
| `gcring_flatten` 连续段下滑 | `gc_wb_values_move(array, dst, src, n)` | 目的范围旧值 shade（memmove 语义） |
| `gcring_flatten` wrap 态 | 换新块 + `gc_wb_store_ptr` | 避开 malloc 临时缓冲；新块黑，拷贝免屏障 |
| `gcring_insert` / `gcring_remove` 移位 | `gc_wb_values_move` | 同 flatten |
| pop / `gcring_pop_front/back` | **无 shade** | 整块扫描（`hdr->size / sizeof(TValue)`），残值仍在快照内 |
| clear / `gcring_clear` | `gc_wb_store_ptr(owner, &array, NULL)` | 丢块即 shade 整块元素，交给 sweep |

`gc_alloc_values` 块零初始化（小块 `gc_span_alloc_slot` 内 memset，大块 calloc），
nil 槽扫描时跳过，故「整块扫描 + pop 不 shade」成立。

## GcRing 取舍（为什么不改 common/ring.h）

`common/ring.h` 是 `void*` 环，消费者含 sqlite3 等**不参与 GC** 的外部代码；
把它 GC 化会迫使所有消费者接受 GC 语义。故新增 `collections/gcring.h`：
**TValue 专用**、header-only、带 `owner` 字段供 `gc_wb_store_ptr` 判色。
`GcRing` 内嵌在 deque/queue 对象里（不是独立 GC 对象），只有 `array` 指向的
VALUES 块是 GC 块。`__pkg__.toml` 无需改动（header-only）。

wrap 态 flatten 原实现用 malloc 临时缓冲倒腾；GC 化后改为**直接分配新块拷贝**，
既去掉 malloc，又因新块生而为黑而免掉拷贝屏障，旧块由发布屏障 shade。

## 计数口径（§14 第 7 项）

VALUES 块计入 GC 堆的字节数 = **槽头 16 + capacity × sizeof(TValue) 16**。
容量按 8→16→32 倍增（`GCRING_MINIMUM_CAPACITY` 4，Stack 首扩 8），
故 24 个元素 ⇒ cap 32 ⇒ **528 B/容器**（16 + 512）。

小样本精确反推（/tmp/gc63_scaled.kl、/tmp/gc63_scaled2.kl，debug，
MAX=64M/4P，每阶段前 `gc.collect()`，200 容器使 KB 精度足够）：

| 阶段 | gc.used() | normal 块数 | 增量解读 |
|---|---|---|---|
| 基线 | 202.1KB | 31 | — |
| 200 空 Stack | 215.5KB | 233 | +202 块（200 容器本体 + list 扩容杂项） |
| 200 Stack ×24 | 318.7KB | 433 | **+200 块 = 每容器 1 个 VALUES 块**；+103.2KB/200 = **528 B** |
| 200 空 Queue | 218.7KB | 233 | 同上 |
| 200 Queue ×24 | 321.8KB | 433 | +103.1KB/200 = **528 B** |
| 200 空 Deque | 221.8KB | 233 | 同上 |
| 200 Deque ×24 | 324.9KB | 433 | +103.1KB/200 = **528 B** |

三者每容器字节增量一致（528 B），与公式吻合。空容器**零 VALUES 块**
（首次 push 才分配），故空容器口径不变（仅容器本体）。

大样本交叉验证（/tmp/gc63_measure.kl，2000 容器 ×24）：

| 阶段 | gc.used() | normal 块数 |
|---|---|---|
| 基线 | 202.9KB | 31 |
| 2000 空 Stack | 328.8KB | 2033 |
| 2000 Stack ×24 | 1.3MB | 4033 |
| 2000 空 Queue | 360.0KB | 2033 |
| 2000 Queue ×24 | 1.4MB | 4033 |
| 2000 空 Deque | 391.3KB | 2033 |
| 2000 Deque ×24 | 1.4MB | 4033 |

2000 × 528 B = 1031.25KB ≈ 1.0MB，与「1.3MB − 328.8KB ≈ 1.0MB」吻合。
各阶段容器在最后一次使用后即被回收（活跃性分析），故每级独立、可直接相减。

**口径注意**：`gc.get_count()` 的 normal = `nr_normal`（上次 sweep 后存活）
+ `gc.count`（自上次收集已结算的分配）。小块分配先记在 `mc->local_count`，
**只在 `gc_refill` 时结算**（gc_cms.c:397），故读数前必须 `gc.collect()`，
否则块数是分批结算的下界。本文所有读数均前置 collect。

改造前这部分存储是 malloc（`Vector`/`Ring`），**完全不进触发计数**；改造后
容器密集负载的触发次数**实测见下「GC 触发次数（E2）」节**；换块瞬间新旧两块并存至本轮 sweep。

## GC 触发次数（E2，`KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行）

回归负载在验收配置（MAX=512K、含显式 `gc.collect()` 驱动）下的周期密度：

| 负载 | cms 4P | cms 1P | stw 4P | stw 1P |
|---|---|---|---|---|
| collections（6.3） | 14 | 15（fallback 1） | 14 | 15 |
| linkedlist（6.4） | 16 | 17（fallback 1） | 16 | 17 |
| dict_satb（6.1，对照） | 17（fallback 1） | 18（fallback 2） | 16 | 18 |

- 两模式周期数基本一致（±1）：触发模型同源（§7），**存储改造对两模式同等生效（E2）**。
- cms 在 512K 下有 1–2 次压力阀回退（同步 STW）；stw 的 fallback 计数恒 0（本就全停）。
- **短程微基准自然触发稀疏**：500 容器 ×24 建后即弃、无显式 collect，MAX=1M/2M 下每类
  仅 0–3 个周期，且 `used` 跨阶段累积（无周期则不回收）。这正是 6.1 的教训——
  **小堆回归必须用显式 `gc.collect()` 驱动周期**，否则测到的是「没触发」而非「触发后正确」。
- **pre/post 对比的限制（如实标注）**：改造前容器存储走 malloc、对触发计数贡献 0，
  故上表是**改造后基线**；严格的改造前后周期差需要重建改造前的树（涉及 git 写操作，
  须由你执行），本轮未做。可推导方向：2000 LinkedList ×24 使计入堆多出 **2.93MB**（实测），
  percent=100 下 minor 触发阈 ≈ 2× 存活，故该增量直接抬高触发阈与达稳态所需周期数。

## 压力

`gc_cms_stress.sh` 本轮由 3 负载扩到 **5 负载**（新增 collections 与 linkedlist
两个 SATB 回归），`all 40` ⇒ 每 profile 基线 400 + 随机 200，三 profile 合计
**1800 次，0 失败**。逐 profile 明细与哨兵口径见 `results-6.4.md`「压力」节。

## 一次自误（非产品缺陷）

新回归首跑四配置全红 `BAD WORKER SUM`。定位为**镜像算式错**：把 FIFO 队列的
`push4/pop4` 当成 LIFO 抵消。实际窗口前移，幸存者是 `[8..11] + [100..103]`，
和 444 而非 60。产品代码正确，修正镜像后一次全过。另修 `co` 别名冲突
（`std/co` vs collections → 别名 `coll`）。
