# 149. GC 无 per-P 本地分配：每次 calloc + 逐块 free，GCLocal 仅登记

← [返回问题索引](issues.summary.md)

- [ ] 未修复：GCLocal 只是「新分配块的本地登记缓冲」，不是空闲内存缓存；分配每次 `calloc`、回收逐块 `free` 还给 glibc
- [ ] 未实施第 1 步：`gc_alloc_block` 快路径去掉两次全 P 扫描（`gc_used_total()`），先看本地 `l->used`
- [ ] 未实施第 2 步：GCLocal 增加按大小分级的空闲链表，清扫回收小块复用（memset 清零保留全零语义）
- [ ] 未实施第 3 步（可选）：页级 span + bump 分配，完全对齐 Go mcache/mspan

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
<summary>🛠 第 1 步：快路径去固定开销（低风险，只改 gc.c）</summary>

触发检查先看本地计数：`l->used` 超阈值、或 `l->used + gc.used_size` 超 `gc.trigger` 时才走慢路径调 `gc_used_total()` 精确汇总。`l->lock` 保留（跨 P 手动 `gc_free` 仍需要）。预期 `gc_alloc_block` 从 ~116 Ir 降到 ~40 Ir，`alloc_obj` 约 1.05–1.1×。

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
<summary>🛠 第 3 步（可选）：页级 span + bump 分配</summary>

按页切块、位图标空闲、清扫只清位，完全对齐 Go mcache/mspan。是否做取决于第 2 步实测。

</details>

<details>
<summary>✅ 验证计划</summary>

每步：全量回归（debug / `KOALA_FAST_EXIT=1` / release / ASan，忽略 issue-147 两个已知失败）；新增 GC 压力测试（极小 trigger、多协程分配、跨 P 手动 `gc_free`）；配对 binary+lib 的 A/B 计时（`LD_LIBRARY_PATH` 指向本次构建）。

</details>