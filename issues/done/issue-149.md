# 149. GC 无 per-P 本地分配：每次 calloc + 逐块 free，GCLocal 仅登记

← [返回问题索引](../issues.summary.md)

- [x] 已回退（2026-12-09，用户决策）：第 1+2 步曾实施并全量回归通过，但主基准 alloc_obj/alloc_list 无墙钟收益，代码全部恢复原版；实验数据存档于下方各实测块
- [x] 第 1 步实测存档：快路径去全 P 扫描，alloc_obj 指令 −4.2%，墙钟在噪声内
- [x] 第 2 步实测存档：分级空闲链表使垃圾密集合成负载 obj_fill **1.83×**（Ir −50%、缺页 −94%），但保留型主基准无收益
- [x] 第 3–5 步全部完成（2026-12-11）：span+bump（Step 4）+ empty span madvise 回收（`KOALA_GC_MALLOC` 开关曾实现后移除，一律 span 模式）（[koala_gc_alloc.md](../../docs/koala_gc_alloc.md) §12 步骤 5）；收益远超 ~1.15–1.3× 重估（alloc_obj 纯计算 1.55×、垃圾密集并发 4–10×）；debug/ASan lit 693/693、ctest 15/14 全绿

---

### 详细描述

<details>
<summary>🔍 现象</summary>

M:N 重构（提交 `a6935b6a`）引入的 `GCLocal`（`include/runtime/gc.h`）只含 `lock / list / used / nblocks / count / id`，**没有任何空闲内存池**：

1. `gc_alloc_block` 每次分配都 `calloc(1, total)`，GCLocal 里没有可复用的块；
2. 清扫路径 `gc_release_block` 对每个死块直接 `free(hdr)`，不还给 GCLocal；
3. 每次分配调用**两次** `gc_used_total()`，每次遍历全部 P（本机 22 核）做原子读；
4. 每次分配拿一次 `l->lock` 互斥锁——唯一原因是手动 `gc_free` 可能从别的 P 摘掉本 P 链表上的块（GC 线程只在 STW 的 `gc_merge_all` 时合并，不抢锁）。

GCLocal 实际只解决「多 P 并发分配不用每次抢全局 `gc.lock`」（64KB `GC_LOCAL_FLUSH` 批量合并），没有解决「内存从哪来」。

</details>

<details>
<summary>📊 影响（callgrind 实测，issue-145 归因数据）</summary>

`alloc_obj`（200 万对象）分配路径固定开销约 450 Ir/对象：

| 项 | Ir | 说明 |
|---|---|---|
| `gc_alloc_block` 自身 | ~116M | 两次全 P 扫描 + 互斥锁 |
| `_int_malloc` | ~123M | 每次 calloc 走 glibc |
| `__libc_calloc2` 包装 | ~66M | 清零本身占比小（~4.8%），**不能简单改 malloc**：并行 GC mark、`gc_alloc_values`、各 `*_new` 依赖全零语义 |
| `free` 系列 | ~140M | 清扫逐块还给 glibc |

另占 44% 的 LL 写缺失（新块冷内存）。`alloc_obj` 与 Go 墙钟差距 ~2.2×（Go 有逃逸分析 + mcache，无法完全追平，mcache 化预估 1.3–1.6×）。

</details>

<details>
<summary>🧪 最小复现</summary>

```koala
# obj_fill.kl：200 万次小对象分配，观察 gc_alloc_block/calloc/free 占比
class P { pub var x int; pub var y int; }
func main() {
    var s = 0
    for var i = 0; i < 2000000; i++ {
        var p = P(i, i)
        s += p.x
    }
    println(s)
}
```

`valgrind --tool=callgrind --cache-sim=yes`（`KOALA_FAST_EXIT=0`，勿用 `--separate-threads=yes`）可见 `gc_alloc_block → calloc → _int_malloc` 链与清扫 `free` 链。

</details>

---

### 修复方案

<details>
<summary>📦 回退记录（2026-12-09）</summary>

用户决策：主基准（alloc_obj/alloc_list 对 Go）无收益，第 1+2 步代码全部回退至原版（`git show HEAD:` 恢复 `include/runtime/gc.h`、`src/runtime/gc.c`，HEAD=506a5f8f）。`docs/koala_co_perf.md` 同步恢复 dictmap 时代版本。

回退时放弃的收益：垃圾密集负载 obj_fill 1.83×（合成微基准，非主基准）。保留的认知（2026-12-09 墙钟实测修正）：① 保留型负载运行期无垃圾，空闲链表/spans 均无复用来源，冷内存缺失是硬底；② alloc_obj 差距大头是 **GC STW 停顿 ~42–49 ms（~25%，实测）** + 退出清理 ~30 ms（fast-exit 可解），合计约对 Go 差距的 2/3；分发单态、指令便宜，不是杠杆；③ alloc_list 是单态吞吐型（非 megamorphic），省 Ir ≠ 省墙钟（A' −288M Ir 仅 1.18×），杠杆在编译期内联（受类型擦除所限）。若未来重启，本文件实测块含完整实现要点与调参数据（自适应上限是关键，固定 1MB 仅 1.1×）；攻 alloc_obj 的优先级应为 **GC 停顿 > fast-exit > 分配路径**（见 issue-145「STW 修正」）。

</details>

<details>
<summary>🛠 第 1 步：快路径去固定开销（低风险，只改 gc.c）</summary>

触发检查先看本地计数：`l->used` 超阈值、或 `l->used + gc.used_size` 超 `gc.trigger` 时才走慢路径调 `gc_used_total()` 精确汇总。`l->lock` 保留（跨 P 手动 `gc_free` 仍需要）。预期 `gc_alloc_block` 从 ~116 Ir 降到 ~40 Ir，`alloc_obj` 约 1.05–1.1×。

</details>

<details>
<summary>📈 第 1 步实测（2026-12-09，已实施）</summary>

实现比原方案更保守：快路径用 `est = gc.used_size + l->used`（2 次原子读）加 slack = `nprocs × GC_LOCAL_FLUSH`（其他 P 未合并缓冲的上界）；`est + total + slack ≤ min(trigger, max_size)` 时数学上保证无需回收、不可能 OOM，直接跳过扫描；否则走原有精确检查。**trigger/OOM 语义与原版逐位等价**（KOALA_GC_MAX=256K 的 OOM panic 消息新旧库完全一致）。

配对 A/B（同一 release binary，旧/新 libkoala.so，交错 5 轮）+ callgrind：

| 项 | 旧 | 新 |
|---|---|---|
| alloc_obj 总 Ir | 1,383,415,646 | 1,325,575,189（**−4.18%**） |
| `gc_alloc_block` self | 116.2M | 81.3M |
| `kl_proc_at`（扫描调用） | 14.0M | 0（分配路径不再调用） |
| `kl_nprocs` | 12.0M | 3.0M |
| alloc_obj 墙钟中位 | ~190 ms | ~190 ms（4% 在 ±10 ms 噪声内） |

结论：扫描固定开销确实消除，但只占总指令 ~4%；墙钟大头仍是 calloc/free（~263M Ir）与新块冷内存缺失（44% LL write miss）——**第 2 步分级空闲链表才是主收益**。回归：debug/release/ASan lit 694/694，ctest 14/14/13（ASan 排除 tsan 用例为既有行为）。

</details>

<details>
<summary>🛠 第 2 步：GCLocal 加按大小分级的空闲链表（中风险，核心）</summary>

- `free_lists[N]`：16B 一档，上限 ~256B，大对象仍走 malloc；
- 清扫时小块不 `free()`，先攒到 GC 侧批次，STW 合并点（`gc_merge_all`，mutator 全停）按 `hdr->owner` 免锁还给各 P；
- 分配优先从本 P 空闲链表弹出，再 `memset` 清零（保留 calloc 全零语义，免审计调用点）；链表空才 `calloc`；
- 手动 `gc_free` 的块走同样回收规则；空闲字节计入 `used` 或设回收上限，避免只涨不降。

预期免掉大部分 `_int_malloc`/`free`（~330M Ir），复用块热在缓存，44% LL 写缺失显著下降；第 1+2 步合计 `alloc_obj` 约 1.3–1.5×。

</details>

<details>
<summary>📈 第 2 步实测（2026-12-09，已实施）</summary>

实现要点（`include/runtime/gc.h` + `src/runtime/gc.c`）：

- 16B 一档共 16 类（payload ≤256B）；**可回收类的新分配按类容量取整**（物理容量 = 32 + cls×16，`hdr->size` 仍记请求值），防止复用时 memset 越界；
- GCHeader 增 `int16 home`（用原 padding，sizeof 仍 32）：sweep 按 home 归还分配 P，单 P 负载 100% 归还本 P；
- GCLocal 增 `free_lists[17]` + `cached`；**cached 不计入 used** → `gc_used()`/trigger/OOM 语义不变（256K 小堆 OOM panic 消息与原版逐位一致）；
- 上限自适应：`max(64KB, trigger/nprocs)`，总缓存量级 ≈ 堆本身。**固定 1MB 上限时 obj_fill 仅 1.1×**（8MB 回收周期只缓存 1MB，命中率 ~12%），自适应后稳态命中 ~100%；
- 分配在原有单个 `l->lock` 临界区内 pop+memset 复用，miss 才 calloc；手动 `gc_free` buffer 路径同样复用，heap 路径保持真 free；`gc_fini` drain 全部缓存（ASan 干净）。

三方 A/B（同一 release binary，原版/第1步/第1+2步库，交错 5 轮，中位）：

| 基准 | 原版 | 第 1+2 步 | 倍率 |
|---|---|---|---|
| obj_fill（2M 垃圾对象，本 issue 最小复现） | 220 ms | **120 ms** | **1.83×** |
| alloc_obj（1M 保留对象） | 180 ms | 170 ms | ~1.06× |
| map_ops | 250 ms | 230 ms | 噪声内偏好 |
| alloc_list / str_concat | 60 ms / <5 ms | 不变 | — |

obj_fill callgrind：总 Ir **1.701B → 0.855B（−49.8%）**，`_int_malloc`/`free` 链基本消失；minor fault **46,159 → 2,782（−94%）**，冷内存写缺失消除。保留型 alloc_obj 收益小是预期内：对象几乎全存活，可回收垃圾少。

回归：debug/release/ASan lit **694/694**×3；ctest 14/14/13（含 `c_gc` 多线程 alloc/free/collect，ASan 排除 tsan 为既有）。第 3 步（页级 span）边际收益已小，暂缓。

</details>

<details>
<summary>🛠 第 3 步（可选）：页级 span + bump 分配</summary>

按页切块、位图标空闲、清扫只清位，完全对齐 Go mcache/mspan。是否做取决于第 2 步实测。

**重新评估 v2（2026-12-09，墙钟实测修正）**：首次重估犯了「Ir 占比 = 墙钟占比」的错误。实测（原版库，`KOALA_GC_DEBUG=stats`×3 轮）：alloc_obj 5 次回收**全 STW**（`gc_do_collect` 在 `gc_stop_world` 后运行，代码注释 "while every mutator is stopped"），停顿合计 **42–49 ms ≈ 墙钟 25%**，是最大单项；退出清理 ~30 ms（17%，fast-exit 可解）；两项合计约占对 Go 差距的 2/3。分发单态、预测完美（Bim≈0）、指令便宜，**不是杠杆**（issue-145 运行时 IC 实测 ~1.0×）。第 3 步 span+bump 只触及剩余的逐对象分配开销（~30–40 ms），保留型负载无垃圾、span 不复用、冷内存写缺失不变，现实预期 ~1.15–1.25×、中高风险——暂缓决定维持。alloc_list 为**单态**吞吐型（megamorphic 是 map_ops，此前误标）：分发 ~53% Ir 但 A' 实测 −288M Ir 仅 1.18×；GC STW ~6 ms（10%）；唯一杠杆是编译期内联，受泛型类型擦除所限（issue-145e）。详见 issue-145「STW 修正」。

</details>

<details>
<summary>📈 第 3 步后续实测（2026-12-11，span+bump 已实施）</summary>

第 3 步（页级 span + bump）后来按独立设计 [koala_gc_alloc.md](../../docs/koala_gc_alloc.md) 重新实施（mcache → mcentral → mheap，Step 4），全量回归通过（debug/ASan lit 693/693，ctest 15/14）。**实测推翻了上面 ~1.15–1.3× 的重估**：

单线程主基准（release，hyperfine 均值，base = 旧 calloc）：

| bench | base | span | span/base |
|---|---|---|---|
| alloc_obj（保留型） | 174.3 ms | 121.0 ms | **0.69×（1.45×）** |
| map_ops | 150.7 ms | 127.6 ms | 0.85× |
| alloc_list / map_fill / map_del / str_concat | — | — | ~1.0×（大块路径，无回归）|

多 mutator 并发（`bench/alloc_mt.kl` vs `bench/go/alloc_mt.go`，8 任务 × 50 万短命堆对象 = 400 万，垃圾密集；Go 用全局 sink 槽强制 `&Point` 逃逸到堆）：

| threads | base | span | go | span/base | span/go |
|---|---|---|---|---|---|
| 1 | 315.8 ms | 75.4 ms | 57.7 ms | 0.24×（4.2×）| 1.31 |
| 2 | 452.1 ms | 63.8 ms | 53.9 ms | 0.14×（7.1×）| 1.18 |
| 4 | 483.0 ms | 52.2 ms | 56.3 ms | 0.11×（9.3×）| **0.93** |
| 8 | 460.6 ms | 48.8 ms | 58.5 ms | 0.11×（9.4×）| **0.83** |

要点：① base **负扩展**（per-P 锁 + 全 P 原子扫描 + 逐块 free 的并发争用），span **正扩展**（无锁 bump 快路径）；② 垃圾密集负载单线程即 4×，印证「复用需要有垃圾」；③ 对 Go：单线程落后 1.31×，**≥4P 反超**（8P 领先 1.20×，Go 受 GC mutator assist 抑制扩展）；④ 重估偏低是因为只算了逐对象分配指令开销，漏掉 bump 页内局部性（消除冷内存写缺失）与按 span 清扫省去的逐块 free。保留型 alloc_obj 的 1.45× 也高于第 1+2 步的 ~1.06×。完整数据见 koala_co_perf.md §14（单线程纯计算口径 + 并发全程墙钟口径）。第 5 步（madvise 回收 / `KOALA_GC_MALLOC` 开关）已于 2026-12-11 完成，见下方记录。

</details>
<details>
<summary>✅ 第 5 步实施（2026-12-11，开关 + madvise 回收）</summary>

`src/runtime/gc.c`：① `GCHeap.use_malloc` + `gc_init` 解析 `KOALA_GC_MALLOC`（`=0` 关、非 `0` 开；ASAN 构建默认开，用 `__SANITIZE_ADDRESS__`/`__has_feature(address_sanitizer)` 检测），`gc_alloc_block` 小对象快路径加 `!gc.use_malloc` 守卫——开启时所有块走第 3 步的大对象（calloc + `GCLarge`）路径，保留 ASAN use-after-free 检测；② `gc_do_collect` 收尾调用 `gc_span_release_empty(&gc.spans, max(trigger/4, 4MB))`，把超额空 span `madvise(MADV_DONTNEED)` 移入 `empty_released`（refill 优先用 `empty_ready`，释放过的最后复用，读回全零）。`gc_span_release_empty` 本体与 `empty_released` 复用早已在 gcspan 模块实现并由 `test_gc_span.c::test_release` 覆盖，本步把它接进 GC 周期。新增 `test_gc.c::test_malloc_switch`（fork 子进程验证 `=1` 全走大对象路径、`=0` 用 span）。验证：`./build-debug.sh` 0 错误/警告；debug lit 693/693 + ctest 15/15；ASan lit 693/693 + ctest 14/14（无 ASAN/泄漏报错）；`alloc_obj`/`map_ops` 在 `KOALA_GC_MALLOC=0/1` 下输出逐位一致（499999500000）。评审修复（同日）：fork 子进程重置继承的 mcache（`test_gc.c` 三处）；perm/root 分配不再计入 `gc.count`（`gc_normal_count` 口径修正，文档 §9 同步）；madvise 回收改用重算后的新 trigger；补齐文档 §10 的 Debug 检查（FREE 槽 payload 第 8 字节后填 `0xDB`、`gc_mark` 断言 `color != 0`、小/大分配 16B 对齐断言）；更新过时注释；ASan 构建下另以 `KOALA_GC_MALLOC=0` 跑 lit 覆盖 span 路径（693/693；`test/lit.cfg` 新增 `KOALA_*` 环境变量透传，lit 默认只透传固定白名单）。二次评审（同日）：初始 trigger 与每轮重算共用 `gc_min_trigger()`（`max(8MB, nprocs×2MB)`，此前 `gc_init` 固定 8MB，P>4 时首轮 GC 偏早）；`gc_fini` 补 `ASSERT(s->owner == -1)`；新增 `test_gc.c::test_span_reclass`（sweep 后 partial 保留 bump/存活槽、全死 span 按 empty 复用）与大对象 payload 16B 对齐断言（45/45）；文档 §8 第 6/7 步顺序与实现对齐（先重算 trigger 再 madvise）。复验：debug lit 693/693 + ctest 15/15；ASan 默认 lit 693/693 + ctest 14/14；ASan span 模式 lit 693/693 + ctest 14/14，均无 sanitizer 报错。三次评审（同日）：`gc_free` 大对象分支不再减 `used_size`/`count`（与小对象一致，统一由 sweep 重算、`gc_fini` 清零），`count` 字段与 `gc_get_count` 注释改为「上次 GC 后分配的普通块数」；两处 trigger 检查补注释说明口径差异（慢路径按已结算量 `>=`，大对象把待分配块计入 `>`）。评审中「`GCHeap.active` 注释错位」经核实为误判（sed 两段范围拼接造成的错觉，注释本就属于 `nr_normal`/`nr_perm`），未改动。Koala 层 `gc` 模块暂不暴露 `old`/`old_size`（阈值 255 下恒 0），留待 issue-156 结论。复验同上全绿。收尾（同日）：按用户决定**移除 `KOALA_GC_MALLOC` 开关**——删 `GC_MALLOC_DEFAULT`/`use_malloc`/env 解析与快路径守卫，所有构建（含 ASAN）一律 span 模式；删 `test_malloc_switch`（45→43 条），`test_span_reclass` 去掉 malloc 模式跳过分支；文档 §10/§12 与 co_perf 同步，明确代价：ASAN 不再检测小对象 use-after-free（槽复用），大对象仍可检测。复验：debug lit 693/693 + ctest 15/15；ASan（span 模式）lit 693/693 + ctest 14/14，无 sanitizer 报错。

</details>
<details>
<summary>✅ 验证计划</summary>

每步：全量回归（debug / `KOALA_FAST_EXIT=1` / release / ASan，忽略 issue-147 两个已知失败）；新增 GC 压力测试（极小 trigger、多协程分配、跨 P 手动 `gc_free`）；配对 binary+lib 的 A/B 计时（`LD_LIBRARY_PATH` 指向本次构建）。

</details>