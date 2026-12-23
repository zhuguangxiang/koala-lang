# Koala GC：P-local 分配器设计

## 1. 目标与原则

1. **只有 owner P 访问自己的 mcache**，不允许其他 P 访问。快路径不加锁、不用原子操作、不调用 calloc。
2. 跨 P 不共享可写结构。**不提供手动释放接口**：`gc_free` 不对外暴露，声明从 `gc.h` 删除，函数改为 `gc.c` 内部的 `static`。mutator 不能直接释放 GC 块，一律由 GC 回收。
3. 全局锁只出现在慢路径：换 span、分配大对象或 perm 对象、GC。
4. GC 仍是 STW 的三色标记清除。保留 `age_threshold` 分代、hooks 和统计。old 分支有一个已知问题，见 [issue 156](../issues/issue-156.md) 和第 13 节。
5. 不兼容旧实现：删除 `GCLocal`、`GCHeader.link` 和 `normal_list`；`gc_free` 改为内部接口。

## 2. 当前代码的问题

| 位置 | 问题 |
|---|---|
| `gc_alloc_block` | 每块都 `calloc`；每次分配都加 `l->lock`；每次都调用 `gc_used_total()` 遍历所有 P |
| `GCLocal` | 双向链表，跨 P 的 `gc_free` 需要加锁和重试 |
| `GCHeader` | 32B，其中 16B 是链表指针 |
| `gc_sweep` | 沿链表追指针逐个 `free`，缓存不友好，也无法把内存还给 OS |
| `gc_free` 调用方 | `gc_free` 是 `gc.h` 里的公开接口；`kl_free_str` 在 mutator 中被直接调用（`builtin.c` 3 处、`funcobj.c`、`native_libs.c`），用来释放临时字符串。G 可能已被偷到另一个 P 上，所以跨 P 释放确实会发生。新设计里 mutator 不再调用 `gc_free`，这个问题随之消失 |

## 3. 内存布局

### 3.1 Span

- 大小 `SPAN_SIZE = 64KB`，按 64KB 对齐，从 arena 切出。每个 arena 4MB、按 4MB 对齐（`mmap` 8MB，把前端和后端各一段多余的部分都 `munmap` 掉，否则每个 arena 会多占 4MB 虚拟地址空间），共 64 个 span。
- arena 的第一个 span 存放 `ArenaHeader` 和 `Span metas[64]`，其余 63 个 span 用来放对象，每个 arena 有 1/64（约 1.6%）不能放对象。`Span` 约 48B，64 个约 3KB，第一个 span 足够。元数据**不放在 span 内部**，否则会破坏对齐和槽的计算。arena 不会被 `munmap`，回收内存时只对空 span 做 `madvise`。
- 一个 span 只放一个 size class 的槽。第 i 个槽的头部在 `base + i * slot_size`，payload 紧跟其后（头部后 16B），两者都是 16 字节对齐。`nslots = SPAN_SIZE / slot_size`。
- **只有小对象在 arena 里。** 大对象、perm 和 root 块是 `calloc` 出来的，不属于任何 arena。需要找 span 的地方（sweep、`gc_free`）必须先看 `flags & GC_F_SMALL`，只有小对象才按地址查找。
- 从小对象地址找所属的 span：
```c
#define ARENA_SIZE ((uintptr_t)4 << 20)
Arena *arena = (Arena *)((uintptr_t)ptr & ~(ARENA_SIZE - 1));
Span *span = &arena->metas[((uintptr_t)ptr - (uintptr_t)arena) >> 16];
```

```c
typedef struct _Span {
    List link;          /* 挂在 central 的 partial/full，或 heap 的 empty_ready/empty_released */
    char *base;         /* span 起始地址 */
    uint32_t slot_size; /* 步长：16B 头部 + payload */
    uint16_t nslots;
    uint16_t nfree;     /* 只在 owner 持有或 STW 时准确 */
    uint16_t bump;      /* 下一个从未使用过的槽下标 */
    uint8_t  sizeclass;
    int16_t  owner;     /* 持有的 P id；-1 表示在 central 或 empty 链表上 */
    void    *freelist;  /* 单链，节点是空闲槽的地址（头部地址）；next 存在 slot + 16 */
} Span;
```

### 3.2 对象头（16B，16 字节对齐）

```c
typedef struct _GCHeader {
    uint32_t size;      /* payload 字节数 */
    uint8_t  color;     /* WHITE/GRAY/BLACK；0 表示 FREE 槽 */
    uint8_t  kind;      /* OBJECT/VALUES/BYTES */
    uint8_t  age;       /* 255 表示 perm */
    uint8_t  flags;     /* GC_F_SMALL | GC_F_ROOT */
    uint64_t reserved;  /* 预留 */
} __attribute__((aligned(16))) GCHeader;

_Static_assert(sizeof(GCHeader) == 16, "GCHeader must be 16 bytes");
```

- **头部和 payload 都按 16 字节对齐。** 理由：`TValue` 正好 16B，对齐后数组元素不会跨 cache line；JIT 以后可以用对齐的 16 字节 SSE 指令整体读写一个 `TValue`。
- 和现在的头部相比有三处改动。现在的头部是 `List link`、`size`、`color`、`kind`、`age` 和 `int16_t owner`：
  - 去掉 `link`：块不再挂链表。
  - 去掉 `owner`：块归属哪个 P 改由所在 span 的 `owner` 记录，`GC_IN_HEAP` 宏一并删除。
  - 新增 `flags`。
- flags 只用两位。`GC_F_SMALL` 表示小对象，没有这一位的块就是大对象（带 `GCLarge` 头），所以不另设 `GC_F_LARGE`。`GC_F_ROOT` 表示 root 对象。
- `GC_HEADER` 只在 `gc.c` 内部使用，其他文件没有引用，改头部布局不影响它们。
- `reserved` 就是把对齐产生的 8B 填充写明，不额外占内存。它留给以后使用，例如对象 hash、并发标记位，或 debug 构建下的魔数。
- `GC_HEADER(ptr)` 仍是 `(GCHeader *)ptr - 1`。
- perm 对象用 `age == 255` 表示，不再设单独的标志位；root 对象在此基础上加 `GC_F_ROOT`。
- 大对象有一个 48B 的前置头，其后紧跟 payload，也是 16 字节对齐。`sweep_epoch` 放在这里而非 `GCHeader`：只有大对象需要它，小对象槽不带戳（由 span 的 `sweep_epoch` 承担，见 CMS §7.2）。`hdr` 仍是最后 16B，`GC_HEADER(ptr)=(GCHeader*)ptr-1` 不变：

```c
typedef struct _GCLarge {
    List link;            /* 16 */
    uint32_t sweep_epoch; /* 4：清扫保护戳，CMS §7.3 */
    uint32_t reserved;    /* 4：预留 */
    /* 8B 对齐填充 */
    GCHeader hdr;         /* 16 */
} GCLarge;                /* 48B，其后是 payload */
```

### 3.3 Size class

- 槽的步长 = 16B 头部 + payload。payload 的档位是 16 的倍数，步长也是 16 的倍数。
- 档位划分（共 32 档）：payload 16–128B 每 16B 一档（8 档）；160–512B 每 32B 一档（12 档）；640–2048B 每 128B 一档（12 档）。
- `NUM_CLASSES = 32`，`SMALL_MAX = 2048`（payload 最大值）。
- 查表：`size_to_class[(size + 15) >> 4]` 覆盖前 8 档，更大的两段用移位计算，不建 2KB 的表。

## 4. 每 P 结构：mcache（替换 GCLocal）

```c
typedef struct _MCache {
    Span   *cur[NUM_CLASSES]; /* owner 独占 */
    int64_t local_bytes;      /* 未结算的分配字节，只有 owner 写 */
    int64_t local_count;      /* 未结算的分配数 */
} MCache;
```

- 位置：`Processor.gcl` 改为 `Processor.mc`。
- 所有字段**只有 owner P 写**。GC 线程只在 STW 时访问。其他线程不读这些字段，因此**不需要原子操作**。GC 线程能看到 mcache 的最新值，是因为 STW 的握手本身起内存屏障的作用：mutator 进入 safepoint、GC 线程确认它已停止，这一来一回保证了可见性。GC 线程归还 span 之后的修改，mutator 在离开 safepoint 时同样能看到。
- **P 和 M 一对一绑定。** `kl_m_start` 在启动时设置 `ts->p = &allp[i]`，之后不再更换，所以 mcache 跟着 P 走就等于每个线程一份。这是快路径不需要同步的前提。以后如果引入 P 交接（例如阻塞的系统调用期间把 P 交给别的 M），交接前必须先把 mcache 归还给 central。

## 5. 全局结构

```c
typedef struct _MCentral {
    pthread_mutex_t lock;
    List partial;  /* 有空槽 */
    List full;
} MCentral;

typedef struct _GCHeap {
    MCentral central[NUM_CLASSES];
    pthread_mutex_t heap_lock;    /* 保护 arena、empty、large、perm、root */
    List empty_ready;             /* 空 span，物理内存还在，可以直接用 */
    size_t nempty_ready;
    List empty_released;          /* 空 span，已经 madvise 还给 OS */
    size_t nempty_released;
    List large_list;              /* 大对象，GCLarge.link */
    List perm_list, root_list;    /* perm 也走 GCLarge 头 */
    size_t perm_size;             /* perm 和 root 块的总字节，heap_lock 保护 */
    _Atomic size_t used_size;     /* 已结算字节 */
    _Atomic int64_t count;
    size_t trigger, max_size;
    ... /* 保留 GC 线程、safepoint、stats、hooks、gray_dq 等现有字段 */
} GCHeap;
```

## 6. 分配流程

### 6.1 快路径 `gc_alloc_small(p, sc, size, kind)`

```text
s = p->mc.cur[sc]
if s && s->freelist: slot = pop(freelist)
elif s && s->bump < s->nslots: slot = s->base + s->bump++ * slot_size
else: return refill(p, sc, size, kind)
memset(slot, 0, slot_size); 设置 header (color=WHITE, flags=SMALL, size=size)
s->nfree--; p->mc.local_bytes += slot_size; p->mc.local_count++
```

`size` 是申请的字节数，头部的 `size` 字段写的就是它，而不是档位的 `payload` 大小。原因是 scan 会用 `hdr->size / sizeof(TValue)` 计算 VALUES 块的元素个数；如果写的是档位大小，就会扫到槽尾部没有初始化的数据。

快路径不加锁、不用原子操作、不检查 trigger，也不调用 calloc。

- `size < 0` 时 panic。公开接口的参数都是 `int`，例如 `gc_alloc_values(int n)` 和 `gc_alloc_bytes(int size)`，所以不会出现超过 `UINT32_MAX` 的情况。`size == 0` 时按 16B 分配。

### 6.2 慢路径 `refill(p, sc, size, kind)`

1. 若有 `cur[sc]`：加 `central[sc].lock`，先置 `owner = -1`，再将其挂到 `central[sc].full`，然后解锁。只要 span 在 central 的链表上，`owner` 就一定是 -1。
2. **结算** mcache：`atomic_add(used_size, local_bytes)`、`atomic_add(count, local_count)`，然后两者清零。
3. **触发检查**：若 `used_size >= trigger`，调用 `gc_collect()`。此时 P 已不持有该 class 的 span，GC 期间的 flush 会处理其余 class。多个 P 可能同时到达这里，`gc_collect()` 沿用现有的去重方式：每次调用领一个请求编号，由 GC 线程统一执行，后到的请求会并到同一轮里，不会再多触发一轮。
4. 检查上限：无论第 3 步是否触发了 GC，只要 `used_size` 大于 `max_size`，就触发 panic。触发过 GC 的，`used_size` 已经在 sweep 中重算，这里读取的是重算后的值。
5. 加 `central[sc].lock`，从 partial 中取一个 span。若没有，释放 `central[sc].lock`，加 `heap_lock`，先从 `empty_ready` 取，再从 `empty_released` 取，两边都没有才扩展 arena。取出后初始化为 sc：`slot_size`、`nslots`、`sizeclass` 按档位设置，`nfree = nslots`、`bump = 0`、`freelist = NULL`。快路径的 `nfree--` 依赖 `nfree` 的初值是 `nslots`。span 里的旧数据不用清，快路径分配时会对整个槽做 `memset`。
6. 设置 `owner = p->id`，并赋给 `cur[sc] = s`，回到快路径。

`gc_collect()` 已经清空了这个 P 的所有 `cur[]`，所以第 5、6 步拿到的 span 一定是新取的，不涉及 GC 之前的旧 span。

锁的顺序固定为 `central[sc].lock` 在前、`heap_lock` 在后。持有 `heap_lock` 时不得再加任何 central 的锁。

### 6.3 大对象、perm、无 P 线程

- 条件：`size > SMALL_MAX`，或 `kl_m_current() == NULL`（线程没有绑定 M），或 `kl_m_current()->p == NULL`，或者是 perm/root 分配。`kl_m_current()` 返回的是线程局部指针，没有绑定 M 的线程上它是 NULL，所以要先判空再取 `p`。
- 加 `gc.lock`，`calloc(sizeof(GCLarge) + size)`，挂到 `large_list`、`perm_list` 或 `root_list`，并对 `used_size` 原子加 `sizeof(GCLarge) + size`，和小对象按 `slot_size` 计量的口径一致，都包含头部。如果是 perm 或 root 分配，再把 `perm_size` 加上同样的字节数。需要触发 GC 时，先调用 `gc_collect()`，再加锁分配。之后检查上限：`used_size` 大于 `max_size` 时触发 panic，GC 触发过的话这里读取的是 sweep 重算后的值。
- 这条路径频率低，加锁可以接受。
- **无 P 线程不得在 GC 进行期间分配**：sweep 在 GC 线程上不持锁遍历 `large_list`，此时任何走大对象路径的分配都会与它竞争。`gc_alloc_block` 入口的 `ASSERT(gc.state == GC_DONE)` 在 Debug 构建下强制这条约束（与第 8 节 sweep 回调不得分配的约束同源）。
- `gc_alloc_perm*` 在代码里约有 22 处调用，大多在启动时执行，每次一个 `calloc` 可以接受。

### 6.4 分配路径一览

`gc_alloc_block` 是唯一分配入口，分流条件固定，没有运行时开关（`KOALA_GC_MALLOC` 曾短暂存在，2026-12-11 移除）。`size == 0` 先按 16B 处理：

```c
if (age != 255 && size <= SMALL_MAX && ts && ts->p) {
    /* span 快路径：6.1 / 6.2 */
} else {
    /* calloc + GCLarge 前置头：6.3 */
}
```

| 分配 | 路径 | 原因 |
|---|---|---|
| 普通对象，payload ≤ 2048B，线程有 P | **span**：64KB span 内按 32 档切槽，bump/freelist，快路径无锁无原子 | 热路径，性能关键 |
| 普通对象，payload > 2048B | **calloc** + `GCLarge`，挂 `large_list` | 槽是定长的，大对象放 arena 里内部碎片不可控；libc 处理任意尺寸，free 直接还内存，use-after-free 也能被 ASAN 检测 |
| perm/root 块（`age == 255`），不论大小 | **calloc** + `GCLarge`，挂 `perm_list`/`root_list` | 永不回收：放在 span 里会把整个 span 钉住，无法回收也无法 madvise；root 块还要挂在 `root_list` 上供标记阶段调用 `_mark`，而 span 槽没有 `link` |
| 没有 P 的线程（`ts` 或 `ts->p` 为 NULL） | **calloc** | mcache 是 per-P 的，没有 P 就没有快路径可用；受 6.3 的「GC 期间不得分配」约束 |

**无 P 分支是防御性兜底，当前没有常规路径命中它**：主 pthread 就是 M 0（`kl_m_init` 里绑定 `p`），worker M 在 `kl_m_start` 时绑定，树内也没有其他裸线程。它覆盖三种理论场景：

1. GC 线程——唯一真正无 ts 的线程，但收集期间分配被断言禁止，收集之外只等待，不分配；
2. 初始化/退出窗口——`gc_init()` 先于 `init_threads()`，退出时 `kl_m_fini()` 解绑之后还有收尾代码；目前窗口里没有 GC 分配，将来若有，会安全落到 calloc 路径而不是解引用空 mcache；
3. 嵌入方/外部 native 线程——宿主程序在自己的 pthread 里调公开 API，从没走过 `kl_m_set_current`，兜底让这类分配仍然正确，只是没有快路径。

代价是每次小分配多两个判空（`ts && ts->p`），热路径上可忽略。

## 7. 释放：不提供手动释放接口

- **不允许 mutator 直接释放 GC 块**，一律由 GC 回收。
- **`gc_free` 改为内部接口。** `gc.h` 中的声明删除，函数改为 `gc.c` 内部的 `static`，只供 sweep 和 `gc_fini` 调用。建议和现有的 `gc_free_block` 合并成一个 `static void gc_free(GCHeader *hdr)`：
  - 小对象：标为 FREE，压回 freelist，`nfree++`。
  - 大对象：从链表上 unlink，再调用 libc 的 `free`。
- 它原先的两个外部调用方都在 `kl_free_str` 里（`src/objects/strobj.c`，释放 `sobj->data` 和 `sobj`），随 `kl_free_str` 一起删除。原来“跨 P 加锁、重试”的逻辑全部删掉：新设计里只有 STW 期间的 GC 线程会调用它。
- **删除 `kl_free_str`。** 它的声明在 `include/runtime/object.h`，定义在 `src/objects/strobj.c`。它的 5 处调用都是“生成临时字符串，写入后立刻释放”，删掉调用后由 GC 回收：

| 文件 | 位置 |
|---|---|
| `src/modules/builtin.c` | 同一函数内的 3 处 `kl_free_str(s)` |
| `src/objects/funcobj.c` | `_function_fmt` |
| `src/runtime/native_libs.c` | `_default_fmt` |

- 字符串类型的 `_free` 回调是 `str_free`（`src/objects/strobj.c`），只释放 libc 分配的 `offsets`，不涉及 `gc_free`，保持不变。`sobj->data` 是独立的 GC 块，由 sweep 按它自己的颜色回收。
- 因为没有本地释放，`freelist` 只在 sweep 中重建：一次 GC 之后，P 从 central 拿到 partial span 时先用 freelist，用完再 bump。

## 8. GC 流程（STW）

1. `gc_stop_world` 与 `gc_wait_stopped`：保持现状。
2. **flush 所有 mcache**（替换 `gc_merge_all`）：
   - 对每个 P，把每个 `cur[sc]` 归还给 central（有空槽进 partial，否则进 full），并置 `owner = -1`。
   - 结算 `local_bytes` 和 `local_count`。
3. **mark roots**：`root_list` 加 `kl_p_mark`，保持现状。
4. **scan**：保持现状。
5. **sweep**：
   - small：遍历每个 central 的 partial 和 full 中的所有 span，对 `i < bump` 的槽逐个处理：
     - FREE（color 0）：跳过。
     - `age >= threshold`：计为 old，跳过，累加 `old_size`。
     - WHITE：调用 `on_free` 和 `_free`，设为 FREE，压入 freelist，`nfree++`，并累加 freed 统计。
     - BLACK：改回 WHITE；`age < 254` 时才 `age++`，254 是普通块的上限，255 留给 perm。然后累加 alive 统计。
   - span 重新归类：`nfree == nslots` 时进 `empty_ready`（`bump = 0`，freelist 清空）；有空槽进 partial；否则进 full。
   - large：遍历 `large_list`，逻辑同上，白色的直接 free。
   - `used_size` 由 sweep 直接重算。old 块仍然占着内存，必须算进去：`used = alive_size + old_size + perm_size`。其中 `perm_size` 包含 root 块。perm 和 root 块不参与 sweep，这个值来自分配时的累加，见 6.3 节。

   - **注意**：`age >= threshold` 这个分支沿用现有实现，它有一个已知问题，见 [issue 156](../issues/issue-156.md) 和第 13 节：`gc_mark` 遇到 old 块时直接返回，不扫描它引用的对象，阈值小于 255 时会误回收。本设计以阈值保持 255 为前提。
6. `trigger = max(2 × (alive_size + old_size), GC_MIN_TRIGGER)`，不超过 `max_size`。最小 trigger 为 `max(8MB, nprocs × 2MB)`：每个 P 最多有 `NUM_CLASSES × 64KB = 2MB` 的分配尚未结算，阈值太低时 GC 会明显早于预期。初始 trigger（`gc_init`）与每轮重算共用同一公式（`gc_min_trigger()`）。
7. **归还 OS**：如果 `empty_ready` 的字节数 `nempty_ready × SPAN_SIZE` 超过 `max(trigger/4, 4MB)`（trigger 是第 6 步刚重算的新值），把多出的 span 从 `empty_ready` 移到 `empty_released`，并对它们调用 `madvise(MADV_DONTNEED)`。阈值只按 `empty_ready` 计算，所以已经归还过的 span 不会被重复 `madvise`。refill 优先使用 `empty_ready` 里的 span，刚归还过的最后才用。`empty_released` 里的 span 再次被取出时读出来是全零，可以直接复用。
8. `gc_start_world`。

两条约束：

- **sweep 期间的回调不得分配 GC 内存。** sweep 在 GC 线程上调用 `on_free` hook 和类型的 `_free` 回调。GC 线程没有 P，回调里如果分配，会走大对象路径，修改正在遍历的 `large_list`，或者和 `heap_lock` 死锁。现有的 `gcmod_on_free`（`src/modules/gc.c`）只用 `fprintf` 打印，不分配 GC 内存，满足这条约束。
- **M 在 safepoint 之间不得分配。** M 在 `kl_enter_safepoint` 和 `kl_leave_safepoint` 之间被 GC 线程视为“已停止”，GC 线程会在这段时间里清空它的 mcache。

**退出时的清理（`gc_fini`）**

`normal_list` 删除后，`gc_fini` 不能再沿链表逐块释放，改为：

1. 用 `gc_stop()` 停掉 GC 线程，然后 flush 所有 mcache，做法和上面 STW 的第 2 步相同。遍历 span 本身不依赖链表，但归还之后所有 span 的 `owner` 都是 -1，Debug 构建可以对此断言。
2. 遍历所有 arena 的所有 span，对 `i < bump` 且 `color != 0` 的槽调用类型的 `_free` 回调。`color == 0` 的槽已经被 sweep 回收过，`_free` 调用过了，再调一次会让 `str_free` 对同一个 `offsets` 调两次 `free`。只对 `kind == OBJECT` 的块调用。这一步是为了让 `str_free` 这类回调释放 libc 分配的 `offsets`，否则 ASAN 会报泄漏。
3. 遍历 `large_list`、`perm_list` 和 `root_list`，对每个块调用 `_free`，再调用 libc 的 `free`。
4. 对所有 arena 调用 `munmap`。正常运行时 arena 不 `munmap`，进程退出是唯一的例外。

## 9. 统计接口

| 接口 | 新语义 |
|---|---|
| `gc_get_count` | 读取前先结算**调用方 P** 的 mcache（`gc_settle_local`），再返回 `gc.count`，即上次 GC 之后净增的**普通块**数（perm/root 不计入，只反映在 `gc_perm_count`） |
| `gc_normal_count` | 同样先结算调用方 P，再返回上次 GC 后的存活块数（含 old 块）加上已结算的新增数 |
| `gc_perm_count` | 不变 |
| `GCCycleStats` | 增加 `old_size`；其余字段不变，sizes 按 `slot_size` 计算（含内部碎片） |

结算是把调用方 P 的 `local_bytes/local_count` 原子加进全局并清零，属慢路径（读数频率低），快路径仍无锁无原子。因此**单 P 下计数精确**（`test-ut/test_gc_tuple.kl` 的逐次分配差值断言据此通过），多 P 下其他 P 尚未结算的分配仍不计入，是估算。未结算量的上界是每个 P 的 span 粒度（`NUM_CLASSES × 64KB = 2MB`）。

## 10. 调试与 ASAN

- 所有构建（含 ASAN）一律走 span 分配器，没有切换开关（`KOALA_GC_MALLOC` 曾短暂存在，2026-12-11 移除）。`test/lit.cfg` 会把调用方 shell 里的 `KOALA_*` 环境变量（如 `KOALA_GC_MAX`、`KOALA_THREADS`）透传给用例，lit 默认只透传固定白名单。
- `KOALA_GC_PERCENT`（issue-164 B，2026-12-18）：下次触发点 = 存活字节 × (1 + percent/100)，默认 100（即 2× 存活，同 GOGC），合法范围 0–10000，非法值 panic；仍受 `gc_min_trigger` 下限与 `KOALA_GC_MAX` 上限约束。单 P 时回收直接在调用线程执行，不经 GC 线程（issue-164 C）；单 P 模式不支持无 P 线程并发调用 `gc_collect`，见 `gc.h` 注释。gh-146（2026-12-22）：系数字段更名 `minor_percent`（stw/cms 共用），触发点字段更名 `minor_trigger`；cms 下上限改为 full-GC 压力阀 `major_base`（见 `koala_gc_cms.md` §9），stw 行为不变。
- Debug：FREE 槽只填充 payload 第 8 字节以后的部分，值是 `0xDB`。头部和 payload 的第一个字不能动：头部的 `color = 0` 表示 FREE，freelist 的 next 指针存在 payload 的第一个字。`gc_mark` 断言 `color != 0`，分配后断言 `((uintptr_t)ptr & 15) == 0`（小对象和大对象都检查）；GC 进行中（`gc.state != GC_DONE`）分配时断言失败。
- 不对 FREE 槽做 ASAN poison。freelist 的 next 指针就存在 FREE 槽里，poison 之后快路径读取它时会误报。代价是 ASAN 检测不到小对象的 use-after-free（槽会被复用），Debug 的 `0xDB` 填充只能部分缓解；大对象仍是 calloc/free，use-after-free 可被 ASAN 检测。

## 11. 代码修改清单

| 文件 | 修改 |
|---|---|
| `include/runtime/gc.h` | 删除 `GCLocal`、`gc_local_init` 和 `gc_free` 的声明；新增 `MCache`、`gc_mcache_init(MCache*, int id)`；`GCCycleStats` 增加 `old_size`；更新文件头注释里关于 `GCLocal` 的锁和跨 P `gc_free` 争用的说明 |
| 新增 `include/runtime/gcspan.h`、`src/runtime/gcspan.c` | arena、size class 表、span 管理、central 和 empty 池 |
| `src/runtime/gc.c` | 重写分配、flush、sweep 和 `gc_fini`；`GCHeader` 缩为 16B（去掉 `link` 和 `owner`，新增 `flags`，删除 `GC_IN_HEAP`）；新增大对象头；`gc_free` 改为 static 并合并 `gc_free_block`；删除 `normal_list` 和 `gc_local_*` |
| `src/modules/builtin.c`、`src/objects/funcobj.c`、`src/runtime/native_libs.c` | 删除 `kl_free_str` 的直接调用 |
| `src/objects/strobj.c`、`include/runtime/object.h` | 删除 `kl_free_str` 的定义和声明 |
| `include/runtime/co/co.h` | `GCLocal gcl` 改为 `MCache mc` |
| `src/runtime/co/co_p.c`（`kl_p_init` 中） | `gc_local_init` 改为 `gc_mcache_init` |
| `src/modules/gc.c` | 适配统计接口的语义 |
| `test/test-c/test_gc.c`、`test/test-c/test_gc_shadowstack.c` | `gc_local_init(&proc.gcl, 0)` 改为 `gc_mcache_init(&proc.mc, 0)`（`test_gc.c` 第 105 行，`test_gc_shadowstack.c` 第 50 行）；删除 `proc.gcl` 相关的断言（`test_gc.c` 第 398、402 行），改为断言一次 GC 之后 `cur[]` 全部为 NULL；删除手动释放的测试（第 487 行的 `gc_free(a)`） |
| 新增 `test/test-c/test_gc_span.c` | size class 映射；头部与 payload 的对齐；bump 与 freelist；refill；sweep 后 span 归类；empty 回收；大对象；age 阈值；hooks 计数 |
| `src/CMakeLists.txt`、`test/test-c/CMakeLists.txt` | `src` 的 CMake 加入 `gcspan.c`。`test_gc` 和 `test_gc_shadowstack` 是直接编译 `src/runtime/gc.c` 的，要把 `gcspan.c` 加到它们的源文件里；`test_gc_span` 按同样方式新建目标 |

## 12. 实施步骤

每步完成后执行 `./build-debug.sh`、`./test-debug.sh`、`./test-asan.sh`。

1. 删除 `kl_free_str` 和它的 5 处直接调用，以及 `test_gc.c` 里手动释放的测试；`gc_free` 从 `gc.h` 移除并改为 static，去掉跨 P 加锁和重试的逻辑。这一步不依赖其他改动，可以单独验证。
2. 新增 gcspan 模块（arena、size class、span、central）及单测，暂不接入。单测包括：每档的头部和 payload 都是 16 字节对齐，大对象的 payload 也是 16 字节对齐。
3. `GCHeader` 改为 16B，加入大对象头。这一步**所有分配都临时走大对象路径**：普通对象也用 `GCLarge` 头，挂到 `large_list`，同时删除 `normal_list`。原因是 `GCHeader` 去掉了 `link`，普通对象不能再挂链表；而按 span 的分配要到下一步才接入。这个状态可以单独编译和测试（当时靠 `KOALA_GC_MALLOC` 临时开关保留，该开关后已移除）。大对象路径和 perm 在这一步一起完成，`gc_fini` 也相应改为只遍历这三条链表。
4. mcache、refill、STW flush 和按 span 的 sweep 一起接入，把 trigger 检查移到慢路径，小对象从大对象路径切到 span 上。这几项必须在同一步完成：refill 会把对象放进 span，而只有按 span 的 sweep 才能找到它们。
5. empty span 的 madvise 回收。**已实施（2026-12-11）**：`gc_do_collect` 收尾调用 `gc_span_release_empty(keep = max(trigger/4, 4MB))`。`KOALA_GC_MALLOC` 开关曾同日实现（ASAN 默认走大对象路径以保留 use-after-free 检测），评审后决定**移除**：所有构建一律 span 模式，`test_gc.c::test_malloc_switch` 一并删除；代价见第 10 节。debug/ASan lit 693/693、ctest 15/14 全绿。
6. `bench/` 前后对比，多 P 压力测试。**已完成**：数据见 [koala_co_perf.md](./koala_co_perf.md) §14（单线程纯计算口径 + 多 mutator 并发全程墙钟口径，含对 Go）。

## 13. 风险

- **内部指针**：`gc_mark` 只接受块首地址。已确认没有对象把内部指针存进字段：`list->array`、`str->data`、`bytes->data` 在标记时传的都是块首地址；子串和 bytes 视图会共享父对象的 `data`（`strobj.c` 的 `x->data = sobj->data`，`bytesobj.c` 的 `view->data = bytes->data`），但偏移用的是整数字段 `start`、`end`、`offset`，`data + offset` 只作为局部临时指针出现。
- **已排除：realloc/free 混用**。`dictmap.c`、`os.c`、`http_shim.c` 里的 `realloc` 都作用在 libc 分配的缓冲上，不是 GC 块。
- **内存估算延迟**：未结算的量最多为 `nprocs × NUM_CLASSES × 64KB`，即每个 P 2MB。`max_size` 的检查会有这么多偏差；`GC_MIN_TRIGGER` 已按 P 的数量调整，见第 8 节。
- **大对象依赖 libc 的对齐**：大对象的 payload 落在 `calloc` 返回地址后 32B，要求 `calloc` 返回 16 字节对齐的地址。glibc 在 x86_64 和 aarch64 上都满足。
- **临时字符串延迟回收**：`print`、函数 `_fmt` 等路径上的临时字符串不再立即释放，要等下一次 GC。这类字符串都很小，可以接受。
- **old 分支的已知问题**（[issue 156](../issues/issue-156.md)，待讨论）：`gc_mark` 遇到 `age >= age_threshold` 的块直接返回，不扫描它引用的对象。阈值小于 255 时，只被 old 块引用的对象会被误回收。本设计沿用这个分支，前提是阈值保持 255，并且在 issue 156 有结论之前不提供修改阈值的接口。如果讨论后决定去掉分代，第 8 节的 `old_size` 和 trigger 公式相应简化为 `used = alive_size + perm_size`、`trigger = 2 × alive_size`。

## 14. 性能实测

性能数据统一放在 [koala_co_perf.md](./koala_co_perf.md) §14（GC span 分配器性能：单线程主基准纯计算口径 + 多 mutator 并发对比 + 对 Go），本文不再重复。基准用例：`bench/alloc_mt.kl`、`bench/go/alloc_mt.go` 及 `bench/` 既有 alloc/map/str 系。
