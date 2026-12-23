# gh-146 6.4 LinkedList 节点 GC 对象化：验收与计数口径测量（§14 第 7 项）

date: 2026-12-23, host: Linux 7.0.0-48-generic（22 核）
bin: build/debug/bin/koala、build/release/bin/koala、build/asan/bin/koala
原始日志: /tmp/gc64_build.log、/tmp/gc63_*.log、/tmp/gcq_*.log（易失；关键数值以本文件与设计 §8.5/§10.4/§14 为准）

改动范围（生产代码）：`libs/koala/collections/native/collections/linkedlistobj.h`、
`libs/koala/collections/native/linkedlistobj.c`。

- 不透明节点 `LinkedListNode` 由 `malloc/free` 改为 **GC 对象**：
  `OBJECT_HEAD + TValue value + next + prev`，内部类型 `ll_node_type`
  （`_mark` = `gc_mark_value(&node->value)` + `gc_mark(node->next)`，
  非 Koala 类、无方法、**无 `_free`**）。
- **去 sentinel，改 NULL 终止双向链**：`first`/`last` 空表时为 NULL，
  所有节点辅助函数在链尾返回 NULL，调用方不再与哨兵比较。
- 链表本体 `_free` 删除；`_mark` = `gc_mark(first)`（沿 next 传递全链）。
- 迭代器 `_mark` 除 `owner` 外**补 `gc_mark(iter->cur)`**：cur 可能指向已被
  unlink 的节点，该节点不在链上，须由迭代器自己保住。

## 验收

| 门 | 结果 |
|---|---|
| debug gate（test-debug.sh） | lit **743 passed / 0 failed / 1 unsupported**；C 18/18 |
| release gate（test-release.sh） | lit **743 / 0 / 1**；C 18/18 |
| asan gate（test-asan.sh，detect_leaks=1） | lit **743 / 0 / 1**；C 17/17 |
| 新回归 lit `test_gc_cms_linkedlist.kl` | 4 RUN（cms/stw × {4,1}P @512K）全过 |
| 稳定性复跑（cms@512K，4P×20 + 1P×10，与 6.3 回归合计） | **60 次 0 失败** |
| koala 库自测（wombat test koala） | **118/118**，29 包 |
| 压力 `gc_cms_stress.sh all 40`（5 负载） | 见下「压力」节 |

回归覆盖：两端 push/pop、中间 insert/remove、`__setitem__` 覆盖旧值、
clear 丢链、**迭代器跨 `gc.collect()` 存活**、`__eq__` 回调风暴。

## 屏障写点

| 写点 | 原语 | 理由 |
|---|---|---|
| `ll_link_back`：`prev->next` / `ll->first` / `ll->last` | `gc_wb_store_ptr` | C3：改链即发布新节点，shade 被覆盖的旧指针 |
| `ll_link_front`：`next->prev` / `ll->last` / `ll->first` | `gc_wb_store_ptr` | 同上 |
| `ll_link_before`：`prev->next` / `ll->first` / `at->prev` | `gc_wb_store_ptr` | 同上 |
| `ll_unlink` 摘值 | `gc_wb_shade(node, &node->value, 1)` | **先 shade 值再改链**：节点即将脱离链，其 value 必须进快照 |
| `ll_unlink` 重接 `prev->next` / `next->prev` / `first` / `last` | `gc_wb_store_ptr` | 改链；**不 free 节点**，交给 sweep |
| `__setitem__` | `gc_wb_store(node, &node->value, v)` | 节点是 GC 对象，覆盖 value 走对象字段屏障 |
| `_ll_clear` | `gc_wb_store_ptr(ll, &first/last, NULL)` | shade 首节点即由其 `_mark` 沿 next **传递保留全链与全部值** |
| 新节点内 `node->prev/next` 初始化 | 见 link 函数 | 新节点生而为黑（§4.1），自身字段写入免屏障；**对既有节点的改链必须走屏障** |

关键不变式：**unlink 只改链 + shade 值，绝不 free**。节点内存由 sweep 回收，
故标记期不会出现「mutator 释放了 marker 正在读的节点」。

## 计数口径（§14 第 7 项）

节点计入 GC 堆的字节数 = **槽头 16 + sizeof(LinkedListNode) 48 = 64 B/节点**
（`OBJECT_HEAD` 16 + `TValue` 16 + `next` 8 + `prev` 8 = 48，落在 64 B 槽类）。
**每个元素一个 GC 块**，与 Stack/Queue/Deque 的「每容器一个块」形成鲜明对比。

小样本精确反推（/tmp/gc63_scaled.kl，debug，MAX=64M/4P，每阶段前 `gc.collect()`）：

| 阶段 | gc.used() | normal 块数 | 增量解读 |
|---|---|---|---|
| 基线 | 202.1KB | 31 | — |
| 200 空 LinkedList | 218.7KB | 233 | +202 块（200 链表本体 + 杂项），**零节点** |
| 200 LinkedList ×24 | 518.7KB | 5033 | **+4800 块 = 200×24 节点**；+300.0KB/4800 = **64 B/节点** |

即 **24 节点/表 ⇒ 1536 B/表**，是同为 24 元素的 Stack/Queue/Deque（528 B/容器）
的 **2.9 倍**。

大样本交叉验证（/tmp/gc63_measure.kl，2000 表 ×24）：

| 阶段 | gc.used() | normal 块数 |
|---|---|---|
| 2000 空 LinkedList | 360.0KB | 2033 |
| 2000 LinkedList ×24 | 3.3MB | 50033 |

+48000 块 = 2000×24 节点；48000 × 64 B = 3000KB ≈ 2.93MB，
与「3.3MB − 360.0KB ≈ 2.95MB」吻合。

**节点成本结论**：LinkedList 的元素存储成本从「malloc 不计入堆」变为
**64 B/元素计入堆**，且块数与元素数同阶（O(n) 块而非 O(1) 块）。
链表密集负载的周期密度高于连续存储容器（**实测 16/17** vs collections 14/15，见下「GC 触发次数（E2）」节）；换链瞬间被摘节点
仍存活至本轮 sweep。这是 GC 安全的必要代价，不是可优化掉的开销——
若将来要降成本，方向是**节点池/块内连续分配**（属后续优化，非本步范围）。

## GC 触发次数（E2）

`KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行，MAX=512K、显式 `gc.collect()` 驱动：

| 负载 | cms 4P | cms 1P | stw 4P | stw 1P |
|---|---|---|---|---|
| **linkedlist（6.4）** | **16** | **17**（fallback 1） | **16** | **17** |
| collections（6.3，对照） | 14 | 15（fallback 1） | 14 | 15 |
| dict_satb（6.1，对照） | 17（fallback 1） | 18（fallback 2） | 16 | 18 |

linkedlist **16/17** 高于 collections **14/15**（同为容器密集，节点块数 O(n) 而非 O(1)）；
dict_satb 17/18 略高，但三者负载形状不同（dict 含类键 hash 回调风暴 + update 合并），
**不构成严格排名**，只作同口径对照。两模式 ±1 一致 ⇒ E2「两模式都生效」成立。
完整口径、微基准稀疏性与 pre/post 对比限制见 [results-6.3.md](results-6.3.md)「GC 触发次数（E2）」节。

## 压力

`test/stress/gc_cms_stress.sh` 本轮由 3 负载扩到 **5 负载**，新增
`test_gc_cms_collections.kl`（sentinel `collections satb ok`）与
`test_gc_cms_linkedlist.kl`（sentinel `linkedlist satb ok`）。
`all 40` ⇒ 每 profile 基线 5×2×40 = **400** + 随机 5×40 = **200**，
三 profile 合计 **1800** 次。

| profile | 基线 | 随机 | 合计 |
|---|---|---|---|
| debug | 0/400 | 0/200 | **0/600** |
| release | 0/400 | 0/200 | **0/600** |
| asan | 0/400 | 0/200 | **0/600** |

**三 profile 合计 0/1800**。cms ≡ stw：哨兵四配置一致，各负载和校验通过
（两回归的 4 RUN 用同一组 CHECK，cms/stw 输出逐字相同）。

## 附：本轮修掉的存量退出窗口缺陷（非 6.3/6.4 引入）

asan gate 首轮在 `test_gc_cms_exit_inflight.kl`（gh-151 回归）4P RUN 上
**2/2 次** heap-use-after-free：

```
READ thread T1: gc_mark_value (gc_cms.c:799) <- instance_mark (typeobj.c:75)
                <- gc_scan <- gc_co_mark <- gc_thread_main
freed by T0:    vector_fini <- type_clear (typeobj.c:280)
                <- kl_fini_static_types (typeobj.c:296) <- koala_finalize (vm.c:226)
```

根因：`koala_finalize` 把 `kl_fini_static_types()` 排在 `gc_quiesce()` **之前**，
在途 CO_MARK 仍在扫描时静态类型元数据已被 main 释放。gh-151 当时只把
`gc_quiesce()` 挪到 `kl_m_stop` 之前（修死锁），漏了类型拆除这一件。

`origin/cms` 分支的顺序是正确的——`gc_quiesce()` 在函数**首行**，注释点名
「静态类型清理、G 释放、`kl_m_stop` 的 stop-count 重平衡」三件不得与周期重叠。
本轮按该分支对齐，把 `gc_quiesce()` 前置到 `vm.c` 函数首行（含注释），
三套 gate 随之全绿（asan lit 743/0/1，0 FAIL）。

与容器改动无关的证据：该负载只 `import "std/gc"`、只用 class+list，
**不加载 `koala_collections.so`**；单跑 0/30、24 路并行 ×12 轮 0/288，
仅全套 lit 争用下必现，属低频时序竞态被负载放大。
