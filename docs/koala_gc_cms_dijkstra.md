# Koala GC：Dijkstra 插入写屏障与 P-local WBBuffer 详解

> 本文解释 [CMS v1 方案](koala_gc_cms_v1.md) 采用的 **Dijkstra 插入写屏障**：
> 为什么记录新引用的目标、为什么不记录旧目标、为什么不在 mutator 中立即标记，
> 以及 WBBuffer 如何与并发标记、STW Remark 和 Sweep 配合。
>
> **实现边界**：截至 CMS v1 步骤 4，已落地 FULL 模式选择、P-local WBBuffer、
> 写屏障存储接口和独立 STW VERIFY；真正的 CMS 并发周期尚未实现。
> 本文中的 `GC_CO_MARK`、Remark 消费和完整回退流程属于已确定的设计协议，
> 不是当前默认运行时已经在执行的并发流程。当前默认仍为完整 STW `GC_FULL`。

## 目录

1. [核心结论](#1-核心结论)
2. [三色标记与漏标问题](#2-三色标记与漏标问题)
3. [Dijkstra 插入屏障为什么记录新目标](#3-dijkstra-插入屏障为什么记录新目标)
4. [为什么不在屏障中立即标记](#4-为什么不在屏障中立即标记)
5. [P-local WBBuffer 的结构与所有权](#5-p-local-wbbuffer-的结构与所有权)
6. [写入、提交与消费的详细时序](#6-写入提交与消费的详细时序)
7. [完整 GC 周期与正确性闭环](#7-完整-gc-周期与正确性闭环)
8. [批量接口、过滤与边界条件](#8-批量接口过滤与边界条件)
9. [资源耗尽与完整 STW 回退](#9-资源耗尽与完整-stw-回退)
10. [与 SATB、立即标记的对比](#10-与-satb立即标记的对比)
11. [当前实现与测试边界](#11-当前实现与测试边界)
12. [常见问题](#12-常见问题)

## 1. 核心结论

以一次引用写入为例：

```koala
a.child = b
```

写屏障关心的是**新建立的引用关系 `a -> b`**，因此记录的是目标 `b` 的地址：

| 内容 | 是否写入 WBBuffer | 原因 |
|---|---|---|
| 源对象 `a` | 否 | Dijkstra 插入屏障保护新建立的边，不以源对象作为记录 |
| 属性槽地址 `&a.child` | 否 | 消费记录时需要的是引用目标，不是槽位 |
| 槽位原来指向的对象 | 否 | 当前不是 SATB 删除屏障 |
| 新引用目标 `b` | 是 | 防止新增引用使尚未标记的目标被漏掉 |
| `b` 的属性或子对象 | 否 | 屏障只记录直接目标，后续由标记扫描展开 |

因此，「WBBuffer 保存新对象」更准确的说法是：

> **WBBuffer 保存并发标记期间新写入引用的目标对象指针。它不要求目标刚刚分配，
> 目标可以是早已存在但仍为白色或灰色的对象。**

另外两个容易混淆的概念：

- **新引用目标**：一次赋值新写入的 `b`，由 WBBuffer 记录。
- **并发期间新分配的对象**：CMS 设计中按黑色分配；其中含引用的
  OBJECT/VALUES 块由 `NewBlackBuffer` 登记，后续强制补扫其子引用
  （BYTES 无子引用，不登记）；它不是 WBBuffer 的定义。

Koala 的处理原则是：

1. Mutator 先完成实际存储。
2. 若处于 `GC_CO_MARK`，将有效的新引用目标追加到当前 P 的 WBBuffer。
3. 屏障只记录，不修改颜色，不操作灰色队列。
4. GC 线程统一消费记录并完成标记（BYTES 直接白→黑，其余白→灰，见 §6.4）。
5. STW Remark 收取全部剩余记录，重扫根和栈，排空标记队列。
6. VERIFY 通过后才允许 Sweep。

## 2. 三色标记与漏标问题

### 2.1 三种颜色的含义

| 颜色 | 含义 | GC 后续动作 |
|---|---|---|
| 白色 | 尚未被本轮标记发现 | 若标记结束仍白且可回收，则 Sweep 释放 |
| 灰色 | 已发现，但自身或子引用尚未扫描完成 | 继续扫描，完成后转黑 |
| 黑色 | 本轮已确认存活；**不代表子引用已扫描完成** | 已扫描者不再重复扫描；新黑对象由 `new_black_queue` 强制补扫 |

标记的目标是得到当前存活对象图的可达闭包。Sweep 不能释放仍被根或其他存活对象引用的对象。

**强三色不变式：黑色对象不得直接引用白色对象。**

STW 标记期间 mutator 停止，引用图不变化，不变式较容易维持。并发标记期间 mutator 仍在修改引用图，黑色对象可能新增一条指向白色对象的边，因此需要写屏障参与维护正确性。

### 2.2 漏标的两个条件

经典漏标场景需要同时满足：

1. 已扫描完成的黑色对象 A 新指向白色对象 C；
2. 原来能够从灰色对象到达 C 的路径被删除。

假设初始引用图为：

```text
Root -> A（黑，已扫描）
Root -> B（灰，待扫描）
B.child -> C（白，尚未发现）
```

Mutator 随后执行：

```koala
a.child = b.child  # A 新增指向 C
b.child = none     # 删除 B 到 C 的旧路径
```

最终引用图为：

```text
Root -> A（黑）
A.child -> C（白）
Root -> B（灰）
```

如果没有任何保护措施：

- A 已扫描完成，GC 不会仅因 A 是黑色就再次扫描它；
- B 后续被扫描时，已经看不到 C；
- C 仍为白色；
- Sweep 错误释放 C；
- A 仍然持有 C，产生悬垂引用。

### 2.3 无屏障时的错误时序

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant M as Mutator
    participant G as GC Thread
    participant A as Object A
    participant B as Object B
    participant C as Object C

    G->>A: 扫描完成，A 置黑
    G->>B: 发现 B，置灰并入队
    Note over C: C 仍为白色

    M->>A: a.child = c，建立 A -> C
    M->>B: b.child = none，删除 B -> C
    Note over A,C: 黑 A 指向白 C，且旧灰路径已消失

    G->>B: 扫描 B，已看不到 C
    Note over G,C: 标记结束，C 仍为白色
    G->>C: Sweep 错误释放 C
    M->>A: 读取 a.child
    Note over M,C: 悬垂引用，可能 use-after-free
```

Dijkstra 插入屏障在 `A -> C` 建立时记录 C，使 C 在 Sweep 前进入标记闭包，破坏第一个漏标条件。

> 上图是一般性的三色并发标记示例，不代表 Koala v1 所有对象都在并发阶段扫描。
> v1 设计将 List、Dict、用户类实例等可变对象延迟到 Remark 扫描，
> 但写屏障仍按统一协议记录新增引用，避免依赖复杂的源对象扫描状态判断。

### 2.4 同一场景：有屏障时的正确时序

对 §2.3 的同一组操作加上插入屏障后：

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant M as Mutator
    participant W as WBBuffer
    participant G as GC Thread

    G->>G: A 已黑，B 灰，C 白
    M->>M: a.child = b.child（A 新增指向 C）
    M->>W: 记录 C（先存储后记录，无 safepoint）
    M->>M: b.child = none（删除 B 到 C 旧路径）
    G->>G: 扫描 B，已看不到 C
    Note over G,W: C 仍为白，但已有受保护的待处理记录
    G->>W: 消费记录（并发消费或 Remark 收取）
    W-->>G: C
    G->>G: C 白转灰，按协议扫描后转黑
    G->>G: VERIFY 通过，Sweep 保留 C
```

对比两图可以看出：屏障没有阻止「删除旧路径」，也没有让 A 重新被扫描，而是保证 C 通过记录进入标记闭包。C 的扫描在 v1 中可能延迟到 Remark（§6.4），但 Sweep 前一定完成。

## 3. Dijkstra 插入屏障为什么记录新目标

### 3.1 记录的是「边」，不是对象快照

赋值 `a.child = b` 建立一条新边 `A -> B`。插入屏障关注这条边可能把尚未发现的 B 接入已扫描区域，因此记录 B。

它不保存完整对象快照，也不保存赋值事件的所有字段。最小记录只需要：

```text
WBBuffer.entries[n] = B 的 GC 对象指针
```

GC 消费记录时读取 B 的当前颜色：

- B 为白：按块类型标记——BYTES 直接置黑（无子引用），OBJECT/VALUES
  置灰入 `gray_dq`，后续按扫描协议展开（见 §6.4）；
- B 为灰：已在标记流程中，无需重复入队；
- B 为黑：本轮已确认存活，无需重复标记；
- B 为 perm/root 等不参与普通回收的对象：写入时已过滤，不应出现在记录中。

同一个对象可以被多个槽位引用，也可以被多次写入，因此 WBBuffer 允许重复记录。重复记录只增加少量处理成本，不影响正确性。

### 3.2 为什么不记录旧目标

假设覆盖属性：

```koala
a.child = new_obj
```

槽位原值为 `old_obj`。Dijkstra 插入屏障关心新边 `A -> new_obj`，所以记录 `new_obj`。

`old_obj` 是否需要存活，取决于覆盖之后是否仍有其他根或对象引用它：

- 若仍被其他存活路径引用，正常标记会发现它；
- 若已经不可达，它可以在本轮或后续合适周期回收；
- 若根和栈仍引用它，Initial Mark 与 Remark 的根/栈扫描负责发现；
- 若可变对象扫描被延迟，Remark 会扫描最终引用图。

记录旧目标是另一类算法——**SATB（Snapshot-At-The-Beginning，开始时快照）删除屏障**——的典型做法。SATB 试图保留标记开始时存在的对象集合，Koala v1 没有选择这套协议。

**不能脱离配套协议直接替换记录内容。** 只记录旧目标无法保护新建立的 `A -> new_obj`；只记录新目标也不等价于维护开始时快照。同时保护新旧引用的混合屏障（Hybrid）也是合法设计，但必须整套设计其标记、收尾和浮动垃圾语义，而不是把两种记录简单叠加（见 §10.1）。

### 3.3 为什么不判断源对象是不是黑色

经典优化可以只在「源为黑、目标为白」时记录，但 Koala v1 选择**不判断源色，记录所有有效的新引用目标**。

原因：

1. 避免 mutator 与 GC 线程并发读取/修改颜色带来的额外同步。
2. 避免写屏障依赖源对象是否已扫描、是否属于 Remark 延迟集合等复杂状态。
3. 让 List、Dict、实例字段和底层存储接口使用统一记录语义。
4. 保守多记录不会导致漏标，GC 消费时可以根据目标颜色去重。

代价是更多记录和一定的浮动垃圾，但换取更简单、更容易验证的并发协议。

### 3.4 为什么先存储，再记录

当前接口的基本顺序是：

```text
1. 将新值写入目标槽位
2. 读取 GC 阶段
3. 提取有效引用目标
4. 追加到当前 P 的 WBBuffer
```

这样记录的是**实际完成的新写入**，批量 move 还可以直接读取移动后的目标区间，避免源区间被覆盖后记录错误对象。

但正确性还有一个重要约束：

> **store 与屏障记录必须处于同一个无 safepoint 区间。**

如果存储完成后、记录之前允许 mutator 响应 STW，可能出现：

```text
新引用已经写入已扫描对象
→ mutator 提前停住
→ WBBuffer 尚无该记录
→ GC 只看到未完成交接的中间状态
```

因此不能把普通函数调用、poll、可能触发 GC 的操作随意插入 store 与 record 之间。复合结构修改也必须把内部多槽写入视为一个受保护的提交边界，而不是只给最后一次赋值加屏障。

### 3.5 缓冲式插入屏障的正确性不变式

经典教科书式的 Dijkstra 屏障在写入时**立即把白色目标染灰**，强三色不变式在任意时刻都成立。Koala 的缓冲式变体只记录、不改色，因此**允许阶段性例外**：CO_MARK 期间黑色对象可以暂时指向白色目标（cms_v1 §2.1）。

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart LR
    A["A 黑色"] --> B["B 白色"]
    W["WBBuffer 记录 B"] -.待处理.-> B
    W --> GC["GC Thread 消费"]
    GC --> Q["按块类型标记（§6.4）"]
```

放宽后的正确性不变式分三条：

1. **新增引用保护（黑→白边）**：CO_MARK 期间新产生的「黑→白」引用，其目标必须被一条**尚未丢弃的屏障记录**保护，或该边被 Remark 的根/栈重扫与延迟对象扫描覆盖；否则本轮必须走完整 STW 回退，不得依赖并发结果。「尚未丢弃的记录」覆盖记录的**完整生命周期**，而不只是两个队列：store 到追加之间的无 safepoint 窗口（§3.4）、P-local buffer（未满或已满未提交）、filled 队列、GC 已摘取但尚未消费完的私有 buffer，直至目标完成标记。
2. **灰色延迟扫描**：`gray_dq` 中延迟扫描的可变对象**仍为灰色**，尚未完成扫描；Remark 扫描其最终引用图并追完闭包后转黑。延迟对象复用灰队，不设独立延迟队列（cms_v1 §3.5 规则 6）。
3. **黑色新分配补扫**：CO_MARK 期间新分配的含引用对象自身为黑但子引用未扫描，由 NewBlackBuffer 登记，STW-2 收取后对 `new_black_queue` **强制补扫**（绕过「非白跳过」）。

灰色延迟与黑色补扫是两种不同的扫描语义，不能合并：前者是正常展开灰对象，后者是对已黑对象打破幂等跳过。

各机制的分工：

| 机制 | 覆盖的情形 |
|---|---|
| P-local WBBuffer 未提交记录 | 刚写入、buffer 未满的黑→白边 |
| filled 队列已提交记录 | buffer 已满并交接的黑→白边 |
| GC 私有消费中的 buffer | 已摘取、尚未完成标记的黑→白边 |
| gray_dq 延迟扫描（Remark 展开） | 可变对象（List/Dict/实例，仍为灰）的最终引用图 |
| NewBlackBuffer 强制补扫 | 新黑对象（黑而未扫）的子引用 |
| 完整 STW 回退 | force_full/内存压力后放弃并发结果，整图重新判定 |

因此「黑可暂指白」不是 bug，而是把强不变式的兑现时刻从「每次写入」推迟到「Sweep 前的不动点」。§7.5 的条件清单就是这一推迟的完整兑现协议；这也解释了为什么 WBBuffer 单独存在并不构成正确性（§4.4）。

## 4. 为什么不在屏障中立即标记

### 4.1 「立即」需要做什么

如果在 `a.child = b` 时直接调用类似 `gc_mark(b)` 的逻辑，mutator 不只是写一个指针，还要：

1. 读取并修改 B 的颜色；
2. 处理多个 mutator 同时标记同一对象的竞争；
3. 将 B 加入灰色队列；
4. 保证颜色修改与入队顺序一致；
5. 处理与 GC 消费、Remark、回退之间的同步。

当前标记核心和 `gray_dq` 按**单 GC 线程独占**设计。让所有 mutator 直接调用它，会把单生产者/单消费者模型变成多线程共享标记模型，需要重新设计颜色原子协议、队列并发安全和扫描所有权。

### 4.2 立即标记的并发结构

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart LR
    P0[Mutator P0] --> M[共享 gc_mark]
    P1[Mutator P1] --> M
    P2[Mutator P2] --> M
    GC[GC Thread] --> M
    M --> Color[并发修改对象颜色]
    M --> Queue[并发操作 gray_dq]
    Color --> Scan[扫描所有权与同步]
    Queue --> Scan
```

这会显著增加高频属性写入的成本，并扩大 GC 核心需要验证的并发状态空间。

### 4.3 延迟标记的当前结构

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart LR
    P0[P0] --> W0[WBBuffer 0]
    P1[P1] --> W1[WBBuffer 1]
    P2[P2] --> W2[WBBuffer 2]
    W0 -->|满时提交| F[Filled Queue]
    W1 -->|满时提交| F
    W2 -->|满时提交| F
    F --> GC[单 GC Thread]
    GC --> Mark[独占 gc_mark]
    Mark --> Gray[gray_dq]
    GC --> Pool[Free Pool]
    Pool --> W0
    Pool --> W1
    Pool --> W2
```

Mutator 的本地快路径只追加指针：

- 不修改目标颜色；
- 不操作 `gray_dq`；
- 不扫描子对象；
- 不获取 WBQueue 锁；
- 不做本地原子计数。

只有缓冲区满时才进入慢路径，批量交接一个包含最多 256 条记录的 buffer。

所以「不立即标记」并不等于「不及时处理」，而是：

> **立即记录，异步批量标记，并在 Sweep 前强制闭合全部记录。**

### 4.4 白色目标暂时保留为什么安全

并发标记阶段不会 Sweep。新目标 B 在被 GC 消费前可以暂时保持白色：引用已被可靠记录（或处于完整 STW 回退保护范围），Remark 会收取全部剩余记录、排空标记队列至不动点，VERIFY 通过后才执行 Sweep。完整的正确性条件清单见 §7.5。

如果缺少这些收尾步骤，仅靠「有 WBBuffer」并不能保证安全。正确性来自完整协议，而不是单个缓冲区。缓冲式屏障与强三色不变式的关系见 §3.5。

## 5. P-local WBBuffer 的结构与所有权

### 5.1 G、M、P 与 GC 的职责

| 层级 | 职责 | 是否持有 WBBuffer |
|---|---|---|
| G（协程） | 执行程序，产生引用写入 | 否 |
| M（系统线程） | 驱动执行，绑定当前 P | 否 |
| P（逻辑处理器） | 执行本地屏障快路径，维护当前缓冲区 | 是 |
| GC 全局状态 | 发布阶段，管理 filled 队列和空闲池 | 管理队列，不作为 mutator 持有 buffer |
| GC 线程 | 消费记录，独占颜色转移和灰色队列 | 临时持有已提交的 buffer |

WBBuffer 属于 P，而不是 G：

- 同一个 P 上多个 G 分时运行，共享该 P 的当前 WBBuffer；
- G 从 P0 迁移到 P1 后，后续记录进入 P1 的 buffer；
- P0 已经产生的记录仍归 P0 管理，不随 G 迁移；
- G yield、park 或迁移不要求强制 flush。

### 5.2 数据结构

当前 `src/runtime/gcwb.h` 的核心结构为：

```c
#define GC_WB_CAP 256

typedef struct _WBBuffer {
    struct _WBBuffer *next;
    uint32_t count;
    void *entries[GC_WB_CAP];
} WBBuffer;
```

字段语义：

- `entries`：新引用目标指针数组；
- `count`：有效记录数量，只有 owner P 在持有期间追加；
- `next`：进入 filled 队列或 free pool 后使用的链表指针。

buffer 使用普通 `malloc` 分配，**绝不能使用 `gc_alloc`**。写屏障可能位于对象分配路径内部，若再进入 GC 分配器，会产生递归触发和锁重入风险。

### 5.3 两个队列与所有权转移

`WBQueue` 管理：

1. **filled 队列**：owner P 提交已满 buffer，GC 线程摘取消费；
2. **free pool**：GC 消费完成后归还，owner P 优先复用。

所有权规则：

```text
P 持有当前 buffer
    → 满后提交 filled
    → GC 独占读取 entries
    → GC 清空 count 并归还 free pool
    → P 重新取得后才可写入
```

完整生命周期状态图（含两条特殊路径：STW Remark 原地复用、替换失败保留回退）：

```mermaid
%%{init: {"look": "classic", "state": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "transitionColor": "#6ea8fe", "transitionLabelColor": "#ffffff", "primaryColor": "transparent", "mainBkg": "transparent", "nodeBkg": "transparent", "stateBkg": "transparent", "stateBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "stateLabelColor": "#ffffff", "specialStateColor": "#ffffff", "edgeLabelBackground": "transparent", "labelBackgroundColor": "transparent", "textColor": "#ffffff"}}}%%
stateDiagram-v2
    state "P-local：owner P 可追加" as PLocal
    state "P-local：已满待提交" as PFull
    state "filled 队列" as Filled
    state "GC 私有消费中" as Consuming
    state "free pool" as Free
    state "满 buffer 保留（force_full）" as Kept

    [*] --> PLocal: 预分配 / 从 free pool 取得
    PLocal --> PFull: 第 256 条记录写满
    PFull --> Filled: 先取得替换，再提交
    Filled --> Consuming: GC 摘取（锁外消费）
    Consuming --> Free: 清 count 归还
    Free --> PLocal: owner P 复用
    PLocal --> PLocal: STW Remark 原地消费，reset 复用
    PFull --> Kept: 替换失败，置 force_full
    Kept --> [*]: 完整 STW 回退清理
    Free --> [*]: 退出时统一 free
```

队列锁只保护链表摘取、插入和所有权交接。内容本身不需要逐项原子操作，因为同一时刻只有一个所有者访问有效记录。

**锁内禁止执行复杂工作**：不得调用 `gc_collect`、poll、对象 `_mark`、malloc/free，不得获取 GC 锁或分配器锁，也不得等待 mutator 停稳。GC 必须先摘 buffer、释放队列锁，再消费记录。

**GC 为什么可以安全读取非原子的 entries？** 靠 happens-before，而不是逐项原子：

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant P as Owner P
    participant Q as WBQueue Lock
    participant GC as GC Thread

    P->>P: 写入 entries 与 count（普通写）
    P->>Q: lock
    P->>Q: 提交 filled buffer
    P->>Q: unlock
    GC->>Q: lock
    GC->>Q: 摘取 buffer
    GC->>Q: unlock
    GC->>GC: 读取 entries 与 count（普通读）
    Note over P,GC: 同一把锁的 unlock→lock 建立 happens-before
```

三类共享数据的可见性来源各不相同：

| 数据 | 同步机制 |
|---|---|
| 已提交 buffer 的 entries/count | 队列锁的 unlock→lock 顺序 |
| P-local 未提交 buffer | STW 停稳协议（poll page + futex）之后才读取 |
| GC 阶段 `gc.state` | release 发布 / acquire 读取 |

### 5.4 为什么每 P 一个 buffer

若所有 mutator 直接写一个全局数组，每次属性赋值都要竞争全局锁或原子索引。P-local 设计将高频路径变为本地数组追加，只在批量交接时短暂使用全局锁。

这与 MCache 的思路一致：

| 结构 | 本地高频操作 | 全局低频交互 |
|---|---|---|
| MCache | 从当前 span 分配对象 | 向 central/span 层申请或归还 span |
| WBBuffer | 追加引用指针 | 满后提交 filled，消费后回收 buffer |

### 5.5 空间与同步成本

64 位平台上一个 WBBuffer 的指针数组占 256 × 8 = 2048 字节，加上 `next`（8 字节）、`count`（4 字节）与对齐，结构体约 2064 字节。

| P 数量 | 初始 WBBuffer 总大小（约） |
|---:|---:|
| 1 | 2 KB |
| 8 | 16 KB |
| 32 | 65 KB |
| 64 | 129 KB |

不含 filled 队列与 free pool 中额外 malloc 的 buffer。

同步成本按操作分层，不能笼统说「快路径零原子」：

| 操作 | 同步成本 |
|---|---|
| 屏障阶段判断 | 一次 acquire 原子读取 |
| P-local 追加（count < 256） | 无锁、无原子操作 |
| 满 buffer 慢路径（mutator） | `force_full` 原子检查 + 取替换、提交各一次短锁 |
| GC 消费回收 | 摘取、归还各一次短锁 |

一个 buffer 的完整生命周期共 4 次短锁，摊到最多 256 条记录上。批量提交把全局同步频率降低约两个数量级，但**不代表整体性能提升 256 倍**——每次写入仍要付出阶段读取、引用提取和本地追加的成本，实际开销须基准测试量化（cms_v1 §2.2）。

## 6. 写入、提交与消费的详细时序

### 6.1 屏障关闭：普通存储

当前默认 `GC_FULL` 下，屏障开关由阶段派生：

```text
gc_wb_enabled() = (gc_phase() == GC_CO_MARK)
```

非 `GC_CO_MARK` 时，接口完成实际 store/copy/move，但不记录 WBBuffer。

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant G as Koala G
    participant P as Current P
    participant W as gc_wb_store
    participant S as Object Slot

    G->>W: 写入 new_obj
    W->>S: 完成实际存储
    W->>W: 读取 gc.state
    Note over W: 当前不是 GC_CO_MARK
    W-->>G: 返回，不产生 WBBuffer 记录
```

屏障开关必须运行时读取。JIT 不得根据编译时处于 FULL 就永久省略屏障调用，否则运行时切换到 CMS 后会漏记。

### 6.2 屏障开启：本地追加快路径

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant G as Koala G
    participant W as Write Barrier
    participant S as Object Slot
    participant P as P-local WBBuffer

    G->>W: a.child = b
    W->>S: 写入 b
    W->>W: acquire 读取 gc.state
    Note over W: GC_CO_MARK，屏障开启
    W->>W: 提取并过滤 b
    W->>P: entries[count++] = b
    Note over P: count < 256，无锁、无颜色修改
    P-->>G: 返回继续执行
```

当前快路径不读取 `force_full`。只有 buffer 已满时才进入慢路径检查该标志，避免给每次普通追加增加额外原子读取。

### 6.3 buffer 满：先取得替换，再提交旧 buffer

第 257 次有效记录到来时，当前 buffer 已有 256 条记录。正常慢路径顺序是：

1. 检查 `force_full`；
2. 从 free pool 取得替换 buffer；
3. free pool 为空时，在队列锁外 malloc；
4. 成功后短锁提交旧 buffer；
5. 将 P 的当前指针切换到新 buffer；
6. 将第 257 条记录写入新 buffer。

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant P as Owner P
    participant Q as WBQueue
    participant F as Free Pool
    participant Old as Full WBBuffer
    participant New as Replacement Buffer
    participant GC as GC Thread

    P->>P: 第 257 条记录到来
    P->>Q: 从 free pool 摘取替换 buffer
    Q->>F: 短锁摘取
    F-->>P: New
    P->>Q: 提交 Old 到 filled 队列
    Note over P,Old: 提交后 P 不再访问 Old
    P->>P: p->wb = New
    P->>New: 写入第 257 条记录

    GC->>Q: 摘取 Old
    Note over GC: 释放队列锁后消费
    GC->>GC: 按块类型标记（§6.4）
    GC->>Q: 清空 Old.count，归还 free pool
```

**为什么必须先取得替换 buffer？**

如果先提交旧 buffer，再申请新 buffer，而申请失败，P 会处于没有可写 buffer 的中间状态。当前实现先确保替换成功，再转移旧 buffer 所有权，避免正常提交路径出现空窗。

### 6.4 GC 消费与灰队展开

GC 消费记录时，屏障目标只是标记工作的入口，且**不同 GC 块类型的处理不同**（与生产 `gc_mark` 及 cms_v1 §4.5 一致）：

| GC 块类型 | 白色目标的处理 | 扫描策略 |
|---|---|---|
| `GC_KIND_BYTES` | 直接白→黑，不入灰队 | 无子引用，无需扫描 |
| `GC_KIND_VALUES` | 白→灰入 `gray_dq` | 保持灰色留在 `gray_dq`，Remark 扫描 |
| `GC_KIND_OBJECT` | 白→灰入 `gray_dq` | 按类型白名单决定并发展开或保持灰色延迟 |

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart TD
    A[消费 WBBuffer 目标] --> B{是否白色}
    B -->|否| Z[跳过：灰/黑已在标记流程]
    B -->|是| C{GC 块类型}
    C -->|BYTES| D[直接置黑]
    C -->|VALUES| H[保持灰色留在 gray_dq 延迟]
    C -->|OBJECT| E[置灰入 gray_dq]
    E --> F{类型在并发扫描白名单中}
    F -->|是| G[并发展开子引用后转黑]
    F -->|否| H
    H --> I[STW Remark 统一展开]
```

**v1 初始白名单为空**：除 BYTES 直接染黑外，所有目标都延迟到 Remark 扫描（cms_v1 §4.5）。这避开了 TValue 撕裂读（16 字节非原子）和可变存储并发 realloc 的问题。因此不能把「消费记录」理解为「立即完成目标及其子图的并发扫描」。

WBBuffer 不负责递归扫描 B 的所有子对象。它只保证 B 不因为新增边而漏出标记流程。

### 6.5 未满 buffer 不要求及时 flush

一个 buffer 可能长期只有少量记录。正确性不依赖 G yield 时提交，也不依赖普通 safepoint 主动 flush。

原因：

- mutator 仍在运行时，记录安全保存在 owner P 的 buffer；
- GC 最终进入 STW Remark 后，owner P 已停止；
- GC 可以统一读取所有 P 的未满记录；
- 因此不需要把可能涉及锁和 malloc 的 flush 放进信号敏感的公共 safepoint 慢路径。

主动 `gc_wb_flush()` 即使作为普通上下文优化存在，也只能减少记录滞留，不能成为正确性的必要条件。

## 7. 完整 GC 周期与正确性闭环

### 7.1 CMS 总体时序

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 220, "messageMargin": 40, "boxMargin": 12, "noteMargin": 12, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant M as Mutator P
    participant W as P-local WBBuffer
    participant Q as Filled Queue
    participant G as GC Thread
    participant V as STW VERIFY

    M->>G: 分配达到 trigger，请求 GC（登记 ticket）

    rect rgba(0,0,0,0)
        Note over M,G: STW-1 Initial Mark
        G->>M: poll page + futex 停住所有 mutator
        G->>G: flush mcaches（归还全部 span）
        G->>G: 扫描 root_list 与所有 G 的栈
        G->>G: 发布 GC_CO_MARK
        Note over W: 屏障随阶段开启
        G->>M: 恢复世界
        Note over M: 发起 GC 的 P 仍等待 ticket 完成<br>仅其余 P 恢复并发执行（单 P 无并发 mutator）
    end

    rect rgba(0,0,0,0)
        Note over M,G: Concurrent Mark
        loop 可并发展开的工作与已提交屏障队列未排空（v1 白名单为空：仅屏障记录），且 force_full 未置位
            M->>W: 新引用目标本地追加
            M->>M: 黑色分配，OBJECT/VALUES 记入 NewBlackBuffer
            W->>Q: 满 buffer 批量提交
            G->>Q: 摘取 filled buffer
            G->>G: 按块类型标记（§6.4），白名单展开、其余保持灰色留在 gray_dq
            G->>W: 消费后 buffer 归还 free pool
        end
        Note over G,Q: 无可并发展开的工作且 filled 队列空（正常结束）或 force_full 置位（提前结束）<br>并发工作耗尽 ≠ 闭包完成：gray_dq 延迟灰对象 / 未满记录 / NewBlackBuffer 留待 STW-2
    end

    rect rgba(0,0,0,0)
        Note over M,V: STW-2 Remark + VERIFY + Sweep
        G->>M: 停住所有 mutator
        G->>G: 发布 GC_REMARK，屏障失效
        G->>G: flush mcaches，确定 ticket 截止值
        G->>G: 最终检查 force_full / 内存压力
        alt 正常 Remark
            G->>W: 强制收取所有未满 buffer
            G->>Q: 收取剩余 filled buffer
            G->>G: 收取全部 NewBlackBuffer
            G->>G: 重扫全部根与所有 G 的栈
            G->>G: 强制补扫 new_black_queue
            G->>G: 排空 gray_dq 至不动点（含延迟灰对象）
        else 完整 STW 回退（force_full / 内存压力）
            G->>G: 清理全部屏障缓冲与标记队列
            G->>G: 普通对象与大对象颜色复位为白
            G->>G: 按 GC_FULL 完整重新标记
        end
        G->>V: 独立遍历最终引用图
        V-->>G: 无白可达、无灰残留、无 FREE 引用
        G->>G: Sweep、结算统计、计算下一轮 trigger
        G->>G: 发布 GC_DONE
        G->>M: 恢复世界
    end

    G->>M: 加锁更新 gc.done = 截止值，broadcast 唤醒 ticket 等待者
```

### 7.2 为什么 Remark 必须重扫根和栈

Koala 不给 VM 栈/寄存器写入加屏障，因为这类写入频率极高，给每次寄存器移动增加屏障会显著影响执行性能。

因此并发期间可能发生：

```text
对象 B 从已扫描堆对象移到栈
或栈中的引用被覆盖、移动、重新排列
```

堆插入屏障不覆盖这些栈变化。Initial Mark 和 Remark 都必须完整扫描所有 G 的栈，Remark 还要绕过「非白跳过」限制，确保最终根集合被重新检查。

插入屏障也不记录删除，因此不能仅凭「所有新增目标都已标记」就断言最终引用图完整。Remark 重扫根、栈和延迟可变对象，是 v1 正确性协议的一部分。

### 7.3 STW 后收取未满 buffer 的时序

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant P0 as P0
    participant P1 as P1
    participant G as GC Thread
    participant W0 as WBBuffer 0
    participant W1 as WBBuffer 1
    participant Q as Filled Queue

    G->>P0: 请求停稳
    G->>P1: 请求停稳
    P0-->>G: 已到达 safepoint
    P1-->>G: 已到达 safepoint
    Note over P0,P1: owner 不再追加，buffer 内容稳定

    G->>W0: 读取 entries[0..count)
    G->>G: 标记记录目标
    G->>W0: gc_wb_reset，仅清 count，保留给 P0
    G->>W1: 读取 entries[0..count)
    G->>G: 标记记录目标
    G->>W1: gc_wb_reset，仅清 count，保留给 P1
    G->>Q: 排空剩余已提交 buffer
    G->>G: 继续排空灰队至不动点
```

这里区分两种回收方式：

- **已满并提交**：GC 消费后清空 count，归还 free pool；
- **STW 收取未满**：世界已停，直接消费当前 P 的记录并 `gc_wb_reset`，buffer 原地保留给下一周期。

### 7.4 新分配对象与 WBBuffer 的配合

并发标记期间新分配对象按 CMS 设计直接置黑，避免新对象刚分配就被本轮 Sweep 回收。但「自身为黑」不代表其子引用已经扫描。

例如：

```koala
x = SomeClass()
x.child = old_white_object
```

需要两条机制配合：

1. `x` 黑色分配，并进入 P-local `NewBlackBuffer`，Remark 强制补扫 `x`；
2. `x.child = old_white_object` 产生新引用，`old_white_object` 进入 WBBuffer。

| 机制 | 记录对象 | 解决的问题 |
|---|---|---|
| WBBuffer | 新写入引用的目标 | 新边可能把白色目标接入已扫描区域 |
| NewBlackBuffer | 并发期间新分配的黑色对象 | 新黑对象自身保活，但子引用尚未扫描 |

两者不能互相替代。另外 NewBlackBuffer 只登记含引用的 OBJECT/VALUES 块；BYTES 黑色分配但无子引用，不登记、不补扫（cms_v1 §3.4）。

### 7.5 正确性条件总结

v1 的屏障实验只接入 List、Dict、用户类等指定路径（cms_v1 §1），以下条件在该接入范围内陈述。正常 CMS 与完整 STW 回退是两条不同的兑现路径，不能混用同一份清单：

| 条件 | 正常 CMS Remark | 完整 STW 回退 |
|---|---|---|
| 接入路径的引用写入均可靠记录，store 与记录间无 safepoint | 必须 | 不需要（记录可清理丢弃） |
| filled 队列与所有 P 未满记录逐条消费 | 必须 | 不需要 |
| 全部屏障缓冲与标记队列清理复位 | 消费后自然清空 | 必须 |
| 根与所有 G 的栈强制重扫 | 必须 | 由完整重新标记覆盖 |
| new_black_queue 强制补扫 / gray_dq 排空至不动点（含延迟灰对象） | 必须 | 不需要（颜色复位为白后整图重标） |
| 保留并发标记结果 | 是 | 否 |
| VERIFY 通过（能力边界见 §7.6） | 必须 | 必须 |
| Sweep | 仅上述条件成立后 | 仅重新标记 + VERIFY 通过后 |

两条路径的共同底线：都不允许「丢了记录却仍相信本轮并发结果」的 Sweep（§9.4）。

### 7.6 VERIFY 的能力边界

测试侧 VERIFY 独立维护 visited、工作队列、引用来源链和颜色审计，去重不依赖生产标记颜色；但它仍复用生产的引用枚举设施：`gc_ref_obj` 提取、类型 `_mark()` 回调、`kl_p_mark` 根枚举。因此它验证的是「已枚举引用图上的标记闭包」，不是「引用枚举本身的完整性」。

| 错误类型 | VERIFY 能否发现 |
|---|---|
| 可达白色对象（漏标） | 能 |
| 灰色残留（闭包未完成） | 能 |
| 已枚举边指向 FREE 槽 | 能 |
| `_mark()` 自身遗漏字段 | 不保证（生产与 VERIFY 同漏） |
| 写屏障漏记，但 Remark 补扫兜住 | 不能（结果正确即通过） |
| 写屏障重复/保守记录 | 不能（允许保守过标记） |
| 不可达黑色对象（浮动垃圾/新黑） | 允许存在，不报错 |

所以「VERIFY 通过」不等价于「屏障实现完整」：屏障覆盖必须靠 L1 单元测试直接检查 WBBuffer 记录来验收（cms_v1 §5.1）。

## 8. 批量接口、过滤与边界条件

### 8.1 四类存储接口

| 接口 | 存储语义 | 屏障记录范围 |
|---|---|---|
| `gc_wb_store` | 单 TValue 槽写入 | 新值中的有效对象引用 |
| `gc_wb_copy` | 非重叠批量复制 | 复制完成后的目标区间 |
| `gc_wb_move` | 允许重叠的批量移动 | 移动完成后的目标区间 |
| `gc_wb_store_ptr` | 底层 GC 块指针替换 | 新指针指向的可回收块 |

`gc_wb_copy` 与 memcpy 一样不允许源目标重叠；`gc_wb_move` 与 memmove 一样允许重叠。move 必须读取目标区间，不能读取可能已被覆盖的源区间。

### 8.2 TValue 引用提取

普通对象引用直接取 `val.obj`。接口值需要判断其动态类型是否为引用类型：

| 值类型 | 是否记录 |
|---|---|
| 普通对象引用 | 是 |
| 接口包装的对象引用 | 是 |
| 接口包装的整数/浮点数 | 否 |
| NULL | 否 |
| perm/root 对象 | 否 |
| type 对象 | 否 |

生产写屏障与 VERIFY 必须复用一致的引用提取语义，否则 VERIFY 可能检查了写屏障不会记录的边，或者漏掉实际会被记录的边。

### 8.3 批量写入不是「只记录最后一个」

一次 copy/move 可能写入多个对象引用，每个有效目标都需要记录。例如：

```text
dst[0] = obj_a
dst[1] = 42
dst[2] = obj_b
```

屏障开启时应记录 `obj_a` 和 `obj_b`，不记录整数，也不能只记录最后一个槽位。

### 8.4 Dict key/value 与复合操作

Dict entry 同时包含 key 和 value，两者都可能是对象引用。新增 entry 时，两个槽位都必须按实际写入经过屏障。

删除或覆盖旧值不需要额外记录旧目标，但新写入的 key/value 仍要记录。rehash、紧凑化和 clear 等操作还涉及存储生命周期，不能只考虑颜色；v1 将可变 Dict 的并发扫描延迟到 Remark，避免 GC 扫描正在 realloc/free 的 entries。

### 8.5 栈写入为什么不加屏障

寄存器移动、临时值保存等操作频率远高于堆属性写入，逐次记录会显著扩大解释器和 JIT 的热路径成本。v1 的分工（堆写入记录、栈写入豁免、两次 STW 完整扫栈）及其正确性依据见 §7.2，这是有意识的协议设计，不是遗漏。

## 9. 资源耗尽与完整 STW 回退

### 9.1 正常 buffer 更换失败

当当前 buffer 已满，且：

1. free pool 没有可用 buffer；
2. 普通 malloc 也失败；

屏障不能继续向满 buffer 追加，不能覆盖旧记录，也不能等待 GC 归还 buffer。

当前策略：

- 保留旧 buffer 及其全部记录；
- 设置本轮单调的 `force_full`；
- 实际引用写入仍然完成；
- 放弃本轮 CMS 并发标记结果；
- 进入完整 STW 回退，重新判断整个对象图。

### 9.2 资源耗尽时序

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant M as Mutator P
    participant W as Full WBBuffer
    participant Q as WBQueue
    participant A as malloc
    participant G as GC Thread

    M->>W: 新记录到来，count == 256
    M->>Q: 尝试取得替换 buffer
    Q-->>M: free pool 为空
    M->>A: 尝试 malloc 新 buffer
    A-->>M: NULL
    M->>M: force_full = 1
    Note over M,W: 保留旧 buffer，不覆盖、不追加、不等待
    M->>G: 协调完整 STW 回退

    G->>M: 停住所有 mutator
    G->>G: 切换阶段，使屏障失效
    G->>G: 清理 WBBuffer / filled / NewBlackBuffer
    G->>G: 清理 gray_dq 与 new_black_queue
    G->>G: 普通对象和大对象颜色复位为白
    G->>G: 按 GC_FULL 完整重新标记
    G->>G: VERIFY 最终重新标记结果
    G->>G: Sweep 与统一收尾
    G->>M: 恢复世界
```

### 9.3 为什么 force_full 后可以不再追加

`force_full` 一旦置位，本轮已经确定不能依赖不完整的屏障记录执行 CMS Sweep。后续完整 STW 会重新扫描根和整个对象图，因此不再要求为每次后续写入追加新记录。

必须严格区分：

- **逻辑屏障是否开启**：仍由 `gc.state == GC_CO_MARK` 派生；
- **当前记录是否仍是本轮 CMS 正确性的必要条件**：资源耗尽后已决定放弃本轮 CMS，改由完整 STW 兜底。

不能把 `force_full` 当作普通屏障开关，也不能在置位后仍尝试使用已放弃的并发结果 Sweep。

当前快路径只在 buffer 未满时直接追加，不额外读取 `force_full`。因此其他 P 在回退真正停稳前可能继续产生保守记录，这些记录会在回退清理中丢弃，不影响重新标记的正确性。

### 9.4 为什么不能静默丢记录后继续 CMS

如果 malloc 失败后只是跳过记录，但仍按原并发标记结果 Sweep，就重新引入了漏标：

```text
新引用已经写入
→ 目标未记录
→ 旧路径可能已删除
→ 目标保持白色
→ Sweep 错误释放
```

因此只有两种安全选择：

1. 可靠记录并最终处理；
2. 明确放弃本轮 CMS，完整 STW 重新标记。

不存在「丢一条记录但继续相信本轮并发结果」的第三种安全选择。

## 10. 与 SATB、立即标记的对比

### 10.1 正交的设计维度

「保护什么引用」「何时处理记录」「谁执行标记」是相互独立的设计维度，不应混为一谈。

**维度一：保护什么引用。**

| 算法 | 记录内容 | 维护的目标 |
|---|---|---|
| Dijkstra 插入屏障 | 新引用目标 | 新建立的边不漏标 |
| SATB 删除屏障 | 被覆盖的旧引用目标 | 标记开始时的对象快照 |
| Hybrid 混合屏障 | 按协议同时保护新旧引用 | 两者兼顾（如 Go 的 Dijkstra 插入 + Yuasa 删除） |

**维度二：何时处理记录。**

| 实现方式 | 写入时做什么 | 颜色由谁修改 |
|---|---|---|
| Immediate（立即） | 直接染灰/入队 | mutator + GC，需并发同步 |
| Buffered（缓冲） | 只记录，批量交接 | 消费记录的标记线程 |

**维度三：谁执行标记。** 单 GC 线程独占颜色与灰队，或多个并发标记线程。Buffered 与标记线程数量无关——缓冲式屏障同样可以配合多个标记线程；P-local 是缓冲区的组织方式，也不决定线程数量。

Dijkstra 可以立即也可以缓冲；SATB 同样可以缓冲。Koala v1 的完整选择是：

> **Dijkstra（保护什么） + Buffered（何时处理） + 单 GC 线程（谁执行），缓冲区按 P-local 组织。**

与立即标记的具体对比：

| 对比项 | Koala 当前选择（Buffered） | Immediate 立即标记 |
|---|---|---|
| 本地快路径 | 阶段读取 + 数组追加 | 颜色同步 + 队列入队 |
| 队列并发 | filled 队列低频交接 | 灰色队列需并发安全 |
| 浮动垃圾 | 已记录但后来不可达的目标可能保活 | 取决于具体协议 |

### 10.2 为什么 Koala 选择 Dijkstra + WBBuffer

当前目标是用最小改动实验并发标记，而不是重写整个标记核心：

1. 保留单 GC 线程对颜色和 `gray_dq` 的独占所有权；
2. 将 mutator 高频工作缩减为阶段读取和本地追加；
3. 用 P-local buffer 分摊全局同步成本；
4. 用 STW Remark 处理栈无屏障、可变对象延迟扫描和剩余记录；
5. 资源不足时退回已有 FULL 流程，避免设计不可恢复的失败路径；
6. 用独立 VERIFY 在 Sweep 前检查最终闭包。

这不是唯一正确的并发 GC 算法，而是与 Koala 当前运行时结构和 v1 实验范围匹配的一组设计选择。

### 10.3 浮动垃圾不是漏标

屏障记录只承诺 B 会进入标记闭包，**不代表 B 已经被标记**。假设并发期间记录目标 B，随后 mutator 删除所有指向 B 的路径，按删除时机分两种情况：

- **删除发生在 GC 消费记录之前**：B 可能仍为白色；GC 消费记录时不判断可达性，仍按协议标记 B，B 保活；
- **删除发生在 GC 消费记录之后**：B 已为灰/黑，颜色不因边被删除而回退，B 保活。

两种时序下，正常 CMS 路径都可能保留最终不可达的 B；下一轮 GC 在没有可达路径时可以回收。若本轮走了完整 STW 回退，整图重新判定，B 可以在当轮回收。

这叫**浮动垃圾**，是并发 GC 常见的保守结果。它与漏标方向相反：

| 问题 | 结果 | 安全性 |
|---|---|---|
| 漏标 | 存活对象被释放 | 错误，可能崩溃 |
| 浮动垃圾 | 已死对象暂时保留 | 安全，只增加内存占用 |

## 11. 当前实现与测试边界

### 11.1 已落地

| 部分 | 当前状态 |
|---|---|
| `KOALA_GC=full/cms` 模式选择 | 已落地；cms 当前提示未实现并回退 FULL |
| `GC_FULL` 阶段封装 | 已落地，保持现有完整 STW 流程 |
| P-local WBBuffer / WBQueue | 已落地 |
| `gc_wb_store/copy/move/store_ptr` | 已落地；非 CO_MARK 阶段退化为普通存储 |
| 独立 STW VERIFY | 已落地为测试侧白盒模块，不导出到生产库 |

### 11.2 尚未落地

| 部分 | 当前状态 |
|---|---|
| `GC_CO_MARK` 真实并发周期 | 尚未实现 |
| GC 消费 filled 队列并推进并发标记 | 尚未接入完整周期 |
| STW Remark 收取全部 P 的 buffer | 设计已确定，尚待后续步骤实现 |
| NewBlackBuffer 补扫 / gray_dq 延迟扫描完整流程 | 尚待后续步骤实现 |
| List/Dict/Class/JIT 全路径屏障接入 | 尚待后续步骤实现 |
| force_full 完整 STW 回退协调 | 队列层标志已落地，完整周期协调尚待实现 |

因此，当前不能因为存在 WBBuffer 就认为 CMS 已经启用。默认运行时仍是 FULL，屏障记录路径在真实 GC 周期中不会开启。

### 11.3 当前测试覆盖

- `test_gc_wb.c`：buffer 追加、满提交、free pool 回收、多 P、STW reset、malloc 失败和 `force_full`。
- `test_gc.c`：屏障关闭时 store/copy/move/store_ptr 的存储语义。
- `test_gc_verify.c`：独立 VERIFY 的白漏标、灰残留、FREE 引用、VALUES 内部引用、root、深/宽图、环、perm、资源耗尽。

后续实现真实 CMS 周期时，还需要验证屏障开启状态下存储接口到 WBBuffer 的端到端记录、Remark 收取、并发消费和回退闭环。本文只解释算法与设计，不扩展当前实施范围。

## 12. 常见问题

### Q1：WBBuffer 保存的是新分配对象吗？

不一定。它保存的是**新写入引用的目标指针**。目标可以刚分配，也可以早已存在。并发期间新分配的黑色对象中，含引用的 OBJECT/VALUES 块由 NewBlackBuffer 登记补扫；BYTES 无子引用，不登记。

### Q2：为什么不保存属性槽地址？

因为 GC 消费记录时需要确保目标对象进入标记闭包，直接记录目标指针最简单。槽位可能随后被覆盖、移动或释放，保存槽位反而引入生命周期和并发读取问题。

### Q3：为什么不保存源对象？

Dijkstra 插入屏障关心新边指向谁。Koala 又不判断源色，因此记录源对象没有额外正确性收益，只会增加数据量和扫描成本。

### Q4：为什么不立即把目标置灰？

为了避免多个 mutator 并发修改颜色和操作灰色队列。当前设计让 mutator 立即记录，GC 线程批量消费，保留单线程标记核心。

### Q5：目标暂时是白色，会不会被释放？

并发标记阶段不 Sweep。只要记录可靠保留，并在 Remark 收取、标记闭包和 VERIFY 完成后才 Sweep，就不会因为短暂白色而误释放。

### Q6：为什么 buffer 满了才提交？

批量交接让最多 256 条记录分摊一个 buffer 生命周期固定的 4 次短锁（取替换、提交、摘取、归还，见 §5.5），避免每次属性写入都竞争全局锁。未满记录由 STW Remark 统一收取，正确性不依赖及时 flush。

### Q7：为什么先取得新 buffer，再提交旧 buffer？

确保 P 在转移旧 buffer 所有权前已经有可写替换，避免申请失败后出现无 buffer 的中间状态。申请失败则保留旧 buffer 并触发完整 STW 回退。

### Q8：G 迁移时为什么不需要带走记录？

因为 WBBuffer 属于 P，不属于 G。G 迁移后新记录进入新 P，旧 P 的记录仍由旧 P 管理并在 Remark 收取。

### Q9：不记录旧对象会不会漏标？

在 Koala 的 Dijkstra + 根/栈重扫 + Remark 协议下，旧对象若仍可达，会由最终引用图扫描发现；若不可达，可以回收。只记录旧目标属于 SATB 协议，不能直接替代当前插入屏障。

### Q10：为什么 VERIFY 还需要独立实现？

如果验证直接沿用生产标记的颜色和队列状态，标记自身的缺陷会同时骗过验证。测试侧 VERIFY 用独立 visited/队列从根重新遍历，能发现可达白块、灰残留和 FREE 引用。但它复用 `_mark()` 等引用枚举设施，不能证明枚举本身完整，也不能证明屏障无漏记——能力边界见 §7.6。

---

相关文档：

- [CMS v1 总体设计与实施步骤](koala_gc_cms_v1.md)
- [现有 GC 分配与标记清除设计](koala_gc_alloc.md)