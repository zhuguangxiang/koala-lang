# Koala GC：三色 CMS v1 实验方案（List / Dict / Class）

> 状态：设计稿，并发标记部分未实现。第一版目标：**用最小改动验证三色并发标记的正确性**，
> 只对 List、Dict、用户自定义 class 接入写屏障做实验，其他对象暂不改造；Sweep 保持 STW。
> **已落地**：`GC_FULL` 状态（封装现有全部 STW 流程）+ `KOALA_GC` 环境变量
> （默认 `full`，行为与现状完全一致；`cms` 为实验模式预留，未实现时 printf 提示并回退 full；
> 其他值一律按 full 处理）。
> 前序设计见 [koala_gc_alloc.md](koala_gc_alloc.md)，old 分支已知问题见 [issue 156](../issues/issue-156.md)。
> 历史实现 `src/backup/gc.c` 有 CMS 状态机雏形，可参考但不直接移植。

## 1. 设计目标与实验范围

现有 GC（`src/runtime/gc.c`）已具备：独立 GC 线程、三色标记 + `gray_dq` 灰色队列、
精确根扫描（`root_list` + `kl_p_mark`）、VM 栈 / ShadowStack 扫描、
poll page + futex 的 STW 机制、P-local MCache + Span 分配器。
**当前是「多 mutator + 单 GC 线程 STW 标记清除」：标记 + 清除全程所有 mutator 停止。**
第一版不重新设计 GC，只在现有基础上把「标记」并发化。

第一版选型：

| 功能 | 第一版 |
|---|---|
| 写屏障 | Dijkstra 插入屏障（不判源色，全量记录） |
| 屏障缓冲 | **P 级写屏障**：P-local WBBuffer，与 MCache 同级（§2.3） |
| GC 线程 | 单线程（复用现有线程与 ticket 机制） |
| 并发标记 | 支持（实验模式） |
| 新对象 | 并发标记期间黑色分配 |
| Initial Mark | STW：扫描全部根 + 所有 G 的栈 |
| Remark | STW：重扫全部根 + 栈，排空标记队列 |
| Sweep | 复用现有 STW Sweep（与 Remark 同一次停顿） |
| 实验对象 | 仅 List、Dict、用户自定义 class（实例字段），其他对象不改造 |
| STW 机制 | **保持现状不改动**：poll page + futex，Initial Mark / Remark + Sweep 仍 STW |
| 三色语义 | **与现有 `GC_COLOR_*` 完全一致，不改动**（定义见 §2 章首） |
| 默认模式 | `KOALA_GC=full`（默认）：现有 STW GC，全部流程在 `GC_FULL` 状态下执行 |

**核心设计决策：P 级写屏障（P-local Write Barrier）。** 屏障由 mutator 在堆
引用写入时触发，记录缓冲区归属当前 P（`kl_p_current()`），与 MCache 同级；
G 不持有屏障状态，M 只是执行载体（M 与 P 1:1 绑定）；屏障启停由 GC 全局
统一控制，记录由各 P 本地收集，三色标记由 GC 线程独占执行（详见 §2.3）。

明确不做（实验通过后再评估）：并发 Sweep / sweep epoch、大对象双链表、
SATB / 混合屏障、Dirty Stack、动态 pacing、分代（`age_threshold` 恒 255）、
多线程并行标记、TValue 128 位原子化。

## 2. 三色标记与写屏障

**v1 硬约束：STW 机制与三色语义保持现状，一律不改。**
Initial Mark、Remark + Sweep 仍走现有 poll page + futex 停顿；
不引入并发 Sweep、sweep epoch、第四种颜色或颜色复用。

三色定义与现有代码（`GCHeader.color`，`GC_COLOR_*`）完全一致：

| 颜色 | 值 | 含义 | 转移 |
|---|---|---|---|
| 白 `GC_COLOR_WHITE` | 1 | 尚未被本轮标记；标记结束仍为白 = 垃圾 | 被根扫描 / 灰对象扫描 / 屏障记录发现 → 灰 |
| 灰 `GC_COLOR_GRAY` | 2 | 已发现，子引用尚未完成处理（在 `gray_dq` 或正被扫描；延迟扫描对象也留在 `gray_dq`，不设独立延迟队列） | GC 线程扫描完毕 → 黑 |
| 黑 `GC_COLOR_BLACK` | 3 | 本轮已保留：正常扫描完成或黑色分配（后者仍可能需补扫） | Sweep 复位 → 白（供下一轮使用）；完整回退亦复位（§3.1） |

- `color == 0` 表示 FREE（已释放槽位），**不是标记颜色**，sweep 跳过。
- 叶子块（`GC_KIND_BYTES`，无引用）在 `gc_mark` 中**直接白→黑**，
  不进灰队——现有行为，v1 保持不变。注意区分**底层 GC 块**与**语言层
  对象**：String/Bytes/Tuple 对象均有子引用（`str_mark`/`bytes_mark`/
  `tuple_mark` 展开底层 data/values），**不是叶子**，不得按无引用处理。
- 唯一新增规则：`GC_CO_MARK` 期间新对象直接分配为黑（§3.4），
  这只是初始颜色的选择，不改变已有三色的含义。
- 屏障只记录、不改色；颜色转移仍由 GC 线程独占完成（与现状一致）。

### 2.1 漏标问题

强三色不变式：**黑色对象不得直接引用白色对象。**
STW 下引用图不变，天然满足；并发下 mutator 可以在已扫描（黑）对象里插入新引用，
同时删除旧路径，导致漏标。该不变式是标记正确性的**目标**；CMS 实验存在
阶段性例外（待处理屏障记录、延迟扫描、新黑补扫尚未完成时黑可暂指白），
由 WBBuffer 消费、Remark 重扫与 `new_black_queue` 补扫在 Sweep 前闭合：

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 200, "messageMargin": 40, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant M as Mutator
    participant G as GC Thread

    G->>G: 扫描 list a 完毕, a 置黑
    G->>G: b 入灰队, 尚未扫描
    M->>M: a.append(b[0]) (黑→白 c, 无屏障则无人再标记 c)
    M->>M: b.clear() (删除灰→白路径)
    G->>G: 扫描 b, 已看不到 c
    G->>G: 标记结束, c 仍为白
    G->>G: sweep 释放 c
    M->>M: 读 a[0] → use-after-free
```

两个条件（黑插白 + 删除所有灰到白的路径）同时成立才漏标，破坏任意一个即可。
Dijkstra 插入屏障破坏前者：记录**新**引用的目标。

> 注：上图为**一般性漏标示例**（假设 List 被并发扫描）。v1 实际并发阶段
> 不扫描 List（VALUES 统一延迟到 Remark，§4.5 约束 1），此图仅用于说明
> 插入屏障要解决的不变式破坏，不代表 v1 的真实并发扫描路径。

### 2.2 Dijkstra 插入屏障

> 并发标记期间，写入堆对象的新引用一律记入当前 P 的 WBBuffer，
> **不判断源对象颜色，不在屏障里直接改目标颜色**。标记仍由 GC 线程独占完成。
> 屏障是 **P 级**的：执行在 mutator 上下文，状态归属当前 P，G/M 不持有。

- 快路径：一次 **`gc.state` 阶段原子 load（acquire）** + 本 P buffer 追加
  指针（本地追加无锁无原子）。**屏障开关不另设独立 `wb_enabled` 存储**，
  直接以 `gc.state == GC_CO_MARK` 派生（可封装 `gc_wb_enabled()` 逻辑接口）：
  分配颜色与屏障共享同一阶段事实来源，消除「已见并发阶段却仍见屏障关闭」
  的非法组合，也不增加原子读取次数。**开关必须运行时读取**：JIT 代码不得
  按编译时 GC 状态永久省略屏障，阶段切换不触发 JIT 重编译或代码修补。
  关闭时开销是性能目标而非保证——JIT 字段写入改为 helper 调用（§4.4），
  实际成本须基准测试量化。
- **统一引用提取语义**（与 `gc_mark_value` 一致，gc.c 约 413–427 行）：
  `is_ref` 取 `val->obj`；`is_intf` 且 `tp_is_ref_type(itab->tp)` 才取
  `val->obj`（接口可包装普通数值）；再过滤 NULL、perm/root、type 对象。
  `gc_wb_store` / `gc_wb_copy` / `gc_wb_move` 与 VERIFY 复用同一
  提取逻辑，不得各自实现；`gc_wb_store_ptr` 接收底层 GC 块指针，
  不适用 TValue 对象类型判断。

  | TValue 类型 | 是否记录 |
  |---|---|
  | 普通对象引用 | 是 |
  | 接口包装的对象引用 | 是 |
  | 接口包装的整数 / 浮点数 | 否 |
  | NULL / type / perm / root | 否 |
- 先完成存储、再记录新目标；**store 与屏障记录必须在同一个无 safepoint
  区间内完成**——中间不得响应 GC 停顿，否则新引用可能只存在于已扫描的
  黑对象中、又未入 WBBuffer，Remark 重扫也看不到，造成漏标。
- **栈写入无屏障**（VM 寄存器写入频率过高），两次 STW 各完整扫一遍栈。

新增接口（`include/runtime/gc.h`）：

| 接口 | 用途 |
|---|---|
| `gc_wb_store(TValue *slot, TValue val)` | 单 TValue 写入（list 元素、dict entry、实例字段） |
| `gc_wb_copy(dst, src, n)` | 批量复制（带屏障的 memcpy 替代） |
| `gc_wb_move(dst, src, n)` | 批量移动（扩容、切片） |
| `gc_wb_store_ptr(void **slot, void *val)` | 底层存储指针替换（`list->array` 等） |
| `gc_wb_flush()` | 提交当前 P 未满 buffer（可选优化，仅普通上下文；正确性不依赖，§2.3） |

API 重叠语义契约：`gc_wb_copy` 等价 memcpy，**不允许源目标重叠**；
`gc_wb_move` 等价 memmove，允许重叠，屏障记录**移动完成后的目标区间**
（不得依赖可能已被覆盖的源区间）；`gc_wb_store` 单槽写入；`gc_wb_store_ptr`
底层 GC 块指针写入。

### 2.3 P-local WBBuffer

沿用 MCache 思路：**写屏障是 P 级的，每 P 一个缓冲区，与 `Processor.mc` 同级。**
屏障开关是一次 `gc.state` 阶段原子 load（派生判断，§2.2）；buffer 的本地追加无锁无原子，只有 owner P 写
（M 与 P 1:1 绑定，`allm[i]` 持有 `allp[i]`；G 可在 P 间迁移，但 buffer 不随 G 走）。

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart TB
    G1[G1] --> P0
    G2[G2] --> P0
    G3[G3] --> P1
    G4[G4] --> P1

    subgraph P0[Processor 0]
        MC0[MCache]
        WB0[WBBuffer]
        NB0[NewBlackBuffer]
    end

    subgraph P1[Processor 1]
        MC1[MCache]
        WB1[WBBuffer]
        NB1[NewBlackBuffer]
    end

    WB0 -->|满时提交| Q[全局 filled 队列]
    WB1 -->|满时提交| Q
    Q -->|并发消费| GC[GC 线程]
    GC --> Gray[gray_dq]
    NB0 -->|仅 STW-2 收取| N[new_black_queue]
    NB1 -->|仅 STW-2 收取| N
    N -->|强制补扫| GC
    GC --> Pool[空闲 buffer 池]
    Pool --> WB0
    Pool --> WB1
```

- buffer 固定 256 个指针，malloc 的非 GC 内存（**绝不能用 gc_alloc**，
  屏障可能发生在分配路径内部，不能递归触发 GC），只有 owner P 写。
- 每个 P 预分配 WBBuffer（在 `gc_ready` 时——调度器参与者就绪后；`gc_init`
  先于 `init_threads`，此时 `kl_p_count()` 仍为 0，见 §3.1 启动窗口）。满时先原子检查 `force_full`，再**先取得替换
  buffer**（空闲池取，池空则 malloc），成功后才在普通上下文短锁提交旧
  buffer 到 filled 队列并切换新 buffer——提交后所有权即转移给 GC 线程，
  P 不得再保留或写入旧 buffer。
- **屏障慢路径不得等待 GC 线程推进**：buffer 池和 malloc 都失败时，设置
  全局 `force_full`，保留旧 buffer 及其记录（尚未提交，所有权仍属 P），
  放弃本轮 CMS，按 §3.1 执行完整 STW 回退；不得等待 GC 归还 buffer，也不得
  静默丢记录后继续 CMS。
- `force_full` 检查必须位于 store 与屏障提交之间，且该区间无 safepoint；
  发现回退后先完成当前写入，再进入回退协调，不能把 store 留成半完成状态。
- **`force_full` 置位后的回退等待窗口**：旧 buffer 已满且替换失败后，mutator
  在真正停稳前可能再次写入。此时**完成实际引用写入即可，不再要求新增屏障
  记录**——不得向已满 buffer 追加、不得覆盖已有记录、不得无限重试申请、
  不得在屏障慢路径等待 GC 推进。安全基础：`force_full` 周期内单调置位、
  已置位后不允许恢复正常 CMS Sweep、mutator 始终遵守初始化/发布协议、
  完整 STW 回退重新判定整个对象图可达性。屏障**逻辑开关**仍由
  `gc.state == GC_CO_MARK` 派生（不另设 `wb_enabled`）；「记录是否仍必要」
  由本轮是否已确定放弃 CMS 结果决定，仅在资源耗尽相关慢路径处理，正常
  快路径不额外读取 `force_full`。NewBlackBuffer 同理（§3.4）。
- GC 线程在并发标记循环中消费 filled 队列（白→灰入 `gray_dq`），buffer 还池。
- **G 让出/迁移不改变 buffer 所有权**（buffer 属于 P，不属于 G）：G 从 P0
  迁移到 P1 后，后续写入记入 P1 的 buffer，P0 已有记录仍由 P0 管理。
  flush 语义：

  | 场景 | 是否必须 flush |
  |---|---|
  | WBBuffer 满 | 是（提交 filled 队列） |
  | G yield / park / 迁移到其他 P | 否 |
  | 普通上下文主动 `gc_wb_flush`（可选优化） | 否，仅减少记录滞留 |
  | STW-2 Remark | 是，GC 统一收取所有 P 的未满 buffer |

- **不得把 flush 放进公共 `kl_enter_safepoint()`**：现有 `safepoint_slow()`
  在 SIGSEGV 信号上下文也调用它，普通锁和 malloc 不可重入。信号路径不 flush，
  未满 buffer 由 GC 线程在 STW 后统一收取（§4.5 约束 3）。
- Remark 强制 flush 所有 P 的未满 buffer，再排空至不动点。
- buffer 交接靠「锁 + 队列」建立 happens-before，内容本身无需原子。
- **WBBuffer 队列锁禁止嵌套（v1 最小锁模型）**：该锁只保护 filled 队列
  摘取/提交、空闲池摘取/归还、buffer 所有权交接。持锁期间禁止：调用
  `gc_collect()`、执行 safepoint poll、获取 `gc.lock`、获取分配器锁
  （`central[sc].lock` / `spans.lock`）、malloc/free、调用对象 `_mark`
  或其他回调、等待 mutator 停止。GC 线程必须先摘取 buffer、释放队列锁，
  再执行标记与扫描；同样不得持 `gc.lock` 等待所有 P 停稳（现有
  `gc_thread_main()` 已遵守，CMS 改造保持）。

### 2.4 详细方案解答

**Q：P-local WBBuffer 是什么？是每个 P 的写屏障之后，放对象的吗？**

是的，但有两个关键细节：**存的是「新引用的目标对象指针」，不是写入方对象**；
而且它就是写屏障本身的输出，不是屏障之后的另一个环节。

**它是什么**：每个 P（**逻辑处理器**，不是硬件线程）私有的一个写屏障记录
缓冲区，与 MCache 同级。M 与 P 1:1 绑定（一个 pthread 一个 P），G 在 P 上
分时运行、可迁移。屏障开关是一次 `gc.state` 阶段原子 load（派生判断，§2.2）；本地追加无锁无原子，
只有 owner P 自己写。

**G / M / P / GC 职责划分**：

| 层级 | 职责 | 是否持有 WBBuffer |
|---|---|---|
| G（协程） | 执行程序，产生引用写入 | 否 |
| M（系统线程） | 驱动执行，获取当前 P | 否 |
| **P（逻辑处理器）** | **执行屏障快路径，维护本地记录** | **是** |
| GC 全局 | 控制屏障开关、管理提交队列与空闲池 | 否 |
| GC 线程 | 消费记录、执行三色标记 | 否 |

**存什么**：Dijkstra 插入屏障的语义是「记录新插入的引用指向谁」。例如并发标记期间执行：

```
list[i] = obj    // obj 是白色对象，list 已是黑色
```

屏障做的事就是 `buffer[n++] = obj`——把 **obj 的指针**（新目标）追加进当前 P
的 buffer。不存源对象（list），不存槽位地址，也不在屏障里改 obj 的颜色。
GC 线程之后消费这些记录，把白色目标置灰入 `gray_dq`，从而避免「黑插白」漏标。

只记录普通 GC 对象；NULL、perm/root、type 对象跳过（与 `gc_mark_value` 过滤一致）。
屏障关闭时（非 `GC_CO_MARK` 阶段）快路径只是一次原子 load，直接返回。

**生命周期**：

```
mutator 写堆对象
   └─ 屏障追加指针到本 P 的 buffer（256 个指针，无锁）
        └─ 满了：先取新 buffer（空闲池→malloc），再短锁提交旧 buffer 到 filled 队列
             └─ GC 线程并发标记循环中消费 filled 队列（白→灰），buffer 还池
```

设计要点与原因：

| 要点 | 原因 |
|---|---|
| buffer 用 malloc，绝不用 `gc_alloc` | 屏障可能发生在分配路径内部，不能递归触发 GC |
| 不允许丢记录，也不等待 GC 推进 | 池空先 malloc；仍失败则置 `force_full`、保留记录并完整回退 STW，避免 mutator 等 buffer、GC 等 mutator 停住的循环等待 |
| 必须提交的点只有 buffer 满与 STW 收取；普通上下文 flush 是可选优化 | G 让出/迁移不转移所有权，正确性不依赖 flush；信号上下文不加锁（§4.5 约束 3） |
| Remark 强制 flush 所有 P 的未满 buffer | 最后一次 STW 必须看到全部记录，排空到不动点 |
| 交接靠「锁 + 队列」建立 happens-before | buffer 内容本身不需要原子写 |

**一句话总结**：它是写屏障的本地暂存队列——每个 P 把「并发标记期间新写进堆里的
引用目标」先攒在自己手里（避免每次写入都抢全局锁），攒满再批量交给 GC 线程
去补标记（普通上下文 flush 只是可选优化），未满部分由 GC 在 STW 后统一收取。
这就是「屏障只记录、标记仍由 GC 线程独占」这一 v1 核心决策的落地机制。

## 3. GC 状态机与执行时序

### 3.1 状态机

**已落地**：现有代码重构为 `GC_DONE / GC_FULL` 两态——`GC_FULL` 封装整个现有
STW 流程（mark_roots → scan → sweep，调用顺序不变），由 `KOALA_GC` 选择，
默认 `full`；其他值一律按 full 处理，`cms` 未实现时 printf 提示并回退 full。

CMS 实验模式（`KOALA_GC=cms`）在此基础上扩展出下列阶段，
`gc.state` 改为 `_Atomic` 发布（写 release / 读 acquire），mutator 按阶段
分支；屏障开关由阶段派生，不另设独立存储（§2.2）：

| 状态 | Mutator | 分配 | 写屏障 |
|---|---|---|---|
| `GC_DONE` | 运行 | 白色 | 关闭 |
| `GC_FULL` | STW（默认模式，封装现有全流程） | 否 | 关闭 |
| `GC_MARK_ROOTS` | STW | 否 | 恢复前开启 |
| `GC_CO_MARK` | 运行 | **黑色** | 开启 |
| `GC_REMARK` | STW | 否 | 进入即随阶段失效（记录仍须收齐） |
| `GC_SWEEP` | STW（与 Remark 同一次停顿） | 否 | 关闭 |

```mermaid
%%{init: {"look": "classic", "state": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "transitionColor": "#6ea8fe", "transitionLabelColor": "#ffffff", "primaryColor": "transparent", "mainBkg": "transparent", "nodeBkg": "transparent", "stateBkg": "transparent", "stateBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "stateLabelColor": "#ffffff", "specialStateColor": "#ffffff", "edgeLabelBackground": "transparent", "labelBackgroundColor": "transparent", "textColor": "#ffffff"}}}%%
stateDiagram-v2
    [*] --> GC_DONE

    GC_DONE --> GC_FULL: KOALA_GC=full (默认)
    GC_FULL --> GC_DONE: STW 标记+清除完成

    GC_DONE --> GC_MARK_ROOTS: KOALA_GC=cms, 达到触发阈值
    GC_MARK_ROOTS --> GC_CO_MARK: 根与栈扫描完成, 发布 CO_MARK (屏障随阶段生效)
    GC_CO_MARK --> GC_REMARK: 灰色队列与屏障队列均空 (正常结束)
    GC_CO_MARK --> GC_REMARK: force_full 置位 (提前结束, 不要求排空)
    GC_REMARK --> GC_SWEEP: 标记闭包完成 (不恢复世界)
    GC_REMARK --> GC_FULL: 停稳后发现 force_full/内存压力, 复位后完整 STW 回退
    GC_SWEEP --> GC_DONE: 清除完成, 恢复世界
```

- Remark 与 Sweep 共享一次 STW：标记到不动点后直接复用现有 `gc_sweep()`，
  第一版不做并发清除，避免两类并发问题同时落地。
- **阶段发布必须先于恢复世界**：STW-1 在恢复世界前发布 `GC_CO_MARK`
  （屏障随阶段生效）；STW-2 在结算统计、更新 trigger 后、恢复世界前发布
  `GC_DONE`；恢复世界后再加锁更新 `gc.done` 并 broadcast（§4.5 约束 4）。
  mutator 恢复执行时不得观察到任何 STW 阶段。
- **内存序契约（v1 最低同步要求，先建立可证明的正确性模型，relaxed 优化
  留待步骤 11 测量后决定）**：

  | 数据 | 写入方 | 读取方 | 同步方式 |
  |---|---|---|---|
  | `gc.state` | GC 线程 | GC / mutator | release / acquire |
  | `gc.mode` | 初始化线程 | 全部线程 | 初始化后只读 |
  | `force_full` | 所有 P / GC | GC / P | release / acquire |
  | `gc.active` | GC 线程 | mutator | 保持现有 release / acquire |
  | `gc.nstopped` | mutator | GC | 保持现有 acq_rel / acquire |
  | WBBuffer 内容 | owner P | GC | 队列锁或 STW 交接 |
  | NewBlackBuffer 内容 | owner P | GC | STW 交接 |
  | 对象颜色 | GC 线程、初始化方 | GC 线程 | 所有权协议，不要求原子（§3.5） |
  | ticket 与结果槽 | P / GC | P / GC | `gc.lock` |
  | VERIFY 模式 | GC 线程 | GC 线程 | 普通字段 |
  | 分配统计估计值 | 多 P | 多 P / GC | relaxed，保持现有机制 |

- **恢复同步证明（三条路径，不能笼统认为都经 `gc.active` acquire）**：
  ① SIGSEGV 慢路径停止的 mutator 经 `gc.active` acquire 恢复；② 主动
  `kl_enter_safepoint()` 停止的 mutator（阻塞系统调用、调度器 idle）恢复时
  `kl_leave_safepoint()` 只做 `nstopped` 减一 + poll，**不保证读到
  `gc.active` 的 acquire 值**；③ ticket 等待者经 `gc.lock` 恢复。`mprotect`
  与 volatile poll 不是 C 内存模型中的 acquire 操作。v1 要求：阶段发布
  （release）先于恢复世界，且每条恢复路径在首次分配/写屏障前建立对
  `gc.state` 的 acquire 观察（主动停止路径在 leave 后显式 acquire 读阶段，
  或经 poll 触发的慢路径 acquire）。**步骤 10A 必须提交三条恢复路径的
  happens-before 证明，并以确定性交错测试辅助验证**；单独一次 acquire load
  或测试运行通过都不等于完成 C 内存模型证明。若现有停止协议无法建立所需
  同步关系，则不得进入步骤 10B。证明见
  [`koala_gc_cms_10a_hb.md`](koala_gc_cms_10a_hb.md)（三条路径均经停止门控
  `gc.nstopped` 的 acq_rel RMW 建立同步，`gc.active` 只作唤醒条件）。
- **`force_full` 单调性**：一个 CMS 周期内 `false → true` 后保持到完整
  回退结束；任意 P 与 GC 线程均可置位（release），**mutator 永不清零**，
  并发标记期间不得 `true → false`；仅 GC 线程在 STW 统一收尾时清零
  （§3.1 收尾⑤）。回退原因统计与 `force_full` 状态分别定义；新周期初始化
  不得错误清除已登记的压力请求。
- `GC_CO_MARK` → `GC_REMARK` 有**两类终止条件**：① **无可并发展开的工作**
  且 filled 队列空（正常结束；v1 白名单为空时等价于 filled 队列空——
  `gray_dq` 中的延迟灰对象**不阻塞终止**，留待 Remark 统一展开，见 §3.5
  规则 6）；② **`force_full == true`（提前结束，不要求队列排空）**。
  GC 线程不得在已观察到 `force_full` 后，仍以排空全部并发工作队列作为进入
  STW-2 的必要条件（否则资源耗尽后其他 P 持续写入会无限延迟回退）。
  两类条件都只**请求进入 STW-2，不代表并发标记已经完成**：各 P 未满 buffer
  仍可能有记录，mutator 也可能在停顿前继续写入；只有 STW-2 收取全部 buffer、
  重扫根与栈并排空到不动点（正常路径），才判定标记闭包完成。
- **STW-2 停稳后必须再次检查 `force_full`**：并发循环中的检查只是提前结束
  优化；某个 P 可能在 GC 请求停顿后的最后一次写入才置位。停稳后检查为真
  则直接走完整回退协议，不得进入正常 Remark。
- **STW-2 公共前置步骤（正常与回退共用）**：全部停稳后依次——
  ① flush 全部 MCache（归还各 P `mc.cur[]` 的 span、结算局部计数；
  STW-1 的 flush 不能替代：并发期间 mutator 会重新取得 span，而
  `gc_sweep()` 只遍历 central 链表）；② 在 `gc.lock` 内确定 ticket
  截止值；③ 检查 `force_full`/内存压力，选择正常 Remark 或回退。
  **两条路径进入 Sweep 前所有 P 的 `mc.cur[]` 必须为空**（ASSERT）。
- **请求分类**（在等待 ticket **之前**判定，不得等 GC 返回后才识别）：

  | 条件 | 处理 |
  |---|---|
  | 达到 trigger，未超过 max_size | 普通请求，ticket 合并本轮（§4.5 约束 4） |
  | 已结算用量超过 max_size | 内存压力请求 |
  | 大对象预计分配后超过 max_size（`used + total`） | 内存压力请求 |
  | STW-2 flush 后实际用量超过 max_size | 强制完整回退 |

  现有两条触发路径（小对象 `gc_refill`：`used >= trigger`；大对象：
  `used + total > trigger`）保持触发语义，新增压力判定。**内存压力
  请求**与普通请求不同——CMS 保留本轮新黑对象（大量短命对象可能
  全黑），合并普通周期可能释放不出空间，必须经 `force_full` 升级为
  完整 STW 回退并记录回退原因统计；完整 STW 标记可重新判定其可达性。
  复用 `force_full`，不新增 GC 阶段。
- `force_full`（WBBuffer/NewBlackBuffer 资源耗尽）或内存压力（分配拿不到
  空间）：放弃本轮并发结果，执行**完整 STW 回退协议**（前置步骤同上）：
  1. STW 停住所有 mutator；
  2. 确认屏障已随阶段切换失效，清空所有 P-local WBBuffer、NewBlackBuffer 与 filled 提交队列；
  3. 清空 `gray_dq`、`new_black_queue`；
  4. 复位颜色：普通 arena span **和 `gc.large_list` 大对象**一并置白
     （槽位边界与 Sweep 一致：仅遍历 `i < s->bump` 的已分配槽位，
     FREE（color 0）跳过，perm/root 不复位；大对象只扫 span 会漏，
     重新标记将跳过其子引用）；
  5. 按 `GC_FULL` 流程完整标记-清除一轮；**CMS 模式回退后仍强制执行 VERIFY**
     （验证重新标记后的结果，而非已放弃的并发结果，§5.1）。
  并发期间黑色分配的对象一并复位，由 STW 重新标记。
- **统一收尾协议（正常 CMS 与回退共用，不分别维护）**：① Sweep 完成；
  ② 分配器收尾（执行一次且仅一次，复用现有 gc.c 逻辑）：重算
  `gc.used_size` 与普通对象数、清零 `gc.count`、计算下一轮 `gc.trigger`、
  按**新 trigger** 调 `gc_span_release_empty()` 归还多余空 span、更新
  累计统计并执行 `on_collect` hook；③ 确认写屏障关闭；④ 确认临时队列
  与 P-local buffer 全部清空；⑤ 复位 `force_full`（下一轮 CMS 从干净
  状态开始）；⑥ 发布 `GC_DONE`；⑦ 恢复世界；⑧ 加锁发布 ticket 完成
  结果并 broadcast。
- **启动与退出的 STW 参与者边界**（`gc_wait_stopped(kl_p_count())` 的
  等待目标必须等于实际可停止的 mutator 数）：
  - **启动窗口**：`gc_init` 先于 `init_threads`（此时 `nprocs=0`），
    `kl_p_init(n)` 置 `nprocs=n`，但 worker 到 `kl_m_start` 才创建。
    在 worker 就绪前，只有 M0 一个 mutator；若此间分配触发 GC，
    `gc_wait_stopped(n)` 永远等不齐 → 死锁。**v1 启动策略（方案 A）：
    调度器参与者就绪（`kl_m_start` 完成）前禁止触发 GC**——此间分配
    达到 trigger 不发起回收，超过 `gc.max_size` 直接按既有 OOM 策略
    panic，不引入启动期回收与动态参与者计数。现有 `gc_min_trigger`
    随 P 数抬高阈值可覆盖正常启动分配，但极小 `KOALA_GC_MAX` 会击穿
    该保护。**最小复现：`KOALA_THREADS=4 KOALA_GC_MAX=1`**（1 字节
    确定触发首次 perm 分配阈值检查；`1K` 未必触发），疑似现有 FULL
    路径隐患，步骤 1 前须独立运行复现确认，不混入 CMS 状态机实现。
    启动阶段并非只有 empty_str/bytes 两次分配：`test_proc.c` 存在
    worker 启动前批量创建 G 的场景，方案 A 须覆盖该路径。
  - **退出窗口**：`kl_m_stop` join worker 后以 `kl_leave_safepoint()×
    nworkers` 重平衡停止计数，出现 `nstopped < nprocs` 的窗口。
    **退出静止条件须提前到 `koala_finalize()` 开始拆除运行时资源之前**
    （现有顺序 `kl_jit_fini` → `kl_fini_static_types` → `kl_m_stop` →
    `kl_p_abandon` → `gc_stop/gc_fini`，等到 `gc_stop` 才检查已太晚：
    静态类型清理、剩余 G 资源回收、停止计数重平衡都不得与标记/Remark/
    VERIFY 重叠）。进入拆除前必须满足：

    | 条件 | 要求 |
    |---|---|
    | GC 状态 | `GC_DONE` |
    | 请求 | `gc.requests == gc.done` |
    | 等待者 | 无尚未消费的同步请求结果 |
    | 写屏障 | 已关闭 |
    | GC 临时队列 | 已清空 |
    | 新 GC 请求 | 不再接受 |

    正常退出与 fast-exit 共用同一前置条件；重平衡后不得再启动新周期。
  - **quit 周期边界生效**：GC 线程收到 `gc.quit` 时若正在周期内，
    必须完成当前周期（含统一收尾与 ticket 结果发布）再退出；
    `gc_fini` 的 `ASSERT(gc.state == GC_DONE)` 保持不变。v1 同步请求
    模型下发起 GC 的 G 必须等待周期结束，正常程序退出不会自然发生在
    周期中途；「CO_MARK / STW-2 期间 quit」只能用 GC 线程测试钩子模拟
    退出意图，不得提前销毁调度器或对象资源。

### 3.2 执行时序

```mermaid
%%{init: {"look": "classic", "sequence": {"look": "classic", "useMaxWidth": false, "wrap": true, "mirrorActors": false, "width": 220, "messageMargin": 40, "boxMargin": 12, "noteMargin": 12, "actorFontSize": 15, "messageFontSize": 15, "noteFontSize": 14}, "themeVariables": {"textColor": "#ffffff", "signalColor": "#6ea8fe", "signalTextColor": "#ffffff", "actorLineColor": "#8b98a9", "actorBkg": "transparent", "actorBorder": "#7d9bc1", "actorTextColor": "#ffffff", "noteBkgColor": "transparent", "noteBorderColor": "#7d9bc1", "noteTextColor": "#ffffff", "labelBoxBkgColor": "transparent", "labelBoxBorderColor": "#7d9bc1", "labelTextColor": "#ffffff", "loopTextColor": "#ffffff", "activationBkgColor": "transparent", "activationBorderColor": "#7d9bc1"}}}%%
sequenceDiagram
    participant P as Mutator（每个 P）
    participant GC as GC 线程

    P->>GC: 超过 trigger, 请求 GC
    Note over P: 继续运行到下一个 safepoint

    rect rgba(0,0,0,0)
        Note over P,GC: STW-1 Initial Mark
        GC->>P: 保护 poll page（stop world）
        P-->>GC: 各 P 在 safepoint 自停
        Note over GC: flush mcaches<br>扫描 root_list 与所有 G 的栈<br>发布 GC_CO_MARK、开启写屏障（恢复世界前）
        GC->>P: 恢复 poll page，futex 唤醒
        Note over P: 发起 gc_collect 的 P 仍等待 ticket 完成<br>仅其余 P 恢复并发执行（单 P 无并发 mutator）
    end

    rect rgba(0,0,0,0)
        Note over P,GC: 并发标记 GC_CO_MARK
        loop 可并发展开的工作与屏障队列未排空（v1 白名单为空：仅消费屏障记录）
            P->>P: 黑色分配记入 NewBlackBuffer、List/Dict/实例字段写入记入 WBBuffer
            P->>GC: buffer 满，提交 filled 队列
            GC->>GC: 消费屏障记录（白→灰入 gray_dq）<br>白名单对象并发展开，其余保持灰色留在 gray_dq
        end
    end

    rect rgba(0,0,0,0)
        Note over P,GC: STW-2 Remark + Sweep
        GC->>P: 保护 poll page（stop world）
        P-->>GC: 各 P 在 safepoint 自停
        Note over GC: 发布 GC_REMARK（屏障随阶段自动失效）<br>flush mcaches（归还全部 span）<br>确定 ticket 截止值<br>最终检查 force_full/内存压力
        alt 正常 Remark（force_full 为假）
            Note over GC: 收取全部 WBBuffer 与 NewBlackBuffer<br>重扫根与所有 G 的栈<br>强制补扫 new_black_queue<br>排空 gray_dq 至不动点（含延迟灰对象）
        else 完整 STW 回退（force_full/内存压力）
            Note over GC: 放弃 CMS 临时记录与队列<br>普通对象与大对象颜色复位<br>按 GC_FULL 完整重新标记
        end
        Note over GC: 只读 VERIFY（CMS 模式强制，验证最终标记结果）<br>执行现有 gc_sweep<br>结算统计、计算下一轮 trigger<br>发布 GC_DONE（恢复世界前）
        GC->>P: 恢复 poll page，futex 唤醒
    end

    Note over GC: 加锁更新 gc.done = 截止值<br>broadcast 唤醒 ticket 等待者
```

### 3.3 两次 STW 的职责

| | Initial Mark | Remark |
|---|---|---|
| 停止方式 | 复用 poll page + futex | 同左 |
| MCache | flush | flush |
| root_list / 所有 G 栈 / Task 字段 | 完整扫描 | **强制重扫**（绕过「非白跳过」） |
| 写屏障 | 结束时开启 | 进入即随阶段失效；既有记录强制收齐 |
| 灰色队列 | 只入队根直接引用的对象，不递归 | 排空至不动点 |
| 可变对象（含 List/Dict/类实例，白名单见 §4.5） | 保持灰色留在 `gray_dq`，不并发展开 | 统一展开并追完可达闭包 |
| 并发期间新分配的黑色对象 | —（`GC_CO_MARK` 期间登记到 P-local NewBlackBuffer） | 收取并强制补扫 `new_black_queue`（§3.4） |
| Sweep | 无 | 同一次 STW 内执行 |

两个关键点：

1. **`gc_mark_roots()` 返回不等于栈已扫描**——它只是把 G 入了灰队。
   必须把「扫根」和「扫栈」显式拆开，都在 Initial Mark 内同步完成
   （CallFrame 链、VM 栈含 `max_call_args` 预留区、ShadowStack 全部槽位）。
2. **为什么 Remark 全量重扫**：栈无屏障 + 插入屏障不记录删除，必须重扫兜底。
   Dirty Stack / SATB 是后续优化方向，第一版不做。

**G / Task 扫描模型**（已对照源码）：

- **G 本身是 GC 对象**（`gc_alloc(sizeof(KoalaState))` + `task_type`，
  co_g.c 约 280–281 行）；Task 是 G 的语言层表现，**同一个对象**。
  根枚举须标记 G 对象自身（防回收），并**强制扫描其引用字段与栈**
  （防漏标子引用）——两项独立职责，直接扫栈不能替代标记 G 自身。
- **根枚举复用 `kl_p_mark()`（遍历 `sched.all`）**：Running / Runnable /
  Parked / 等待唤醒 / P 间迁移中的 G 都在 `sched.all`，无需对
  local runq、global runq、runnext 做独立根扫描。
- **已完成 Task 不是根**：`finish()` 写入 `t->result` 后把 G 移出
  `sched.all`（co_g.c 约 131–139 行），此后靠普通对象引用图判定可达
  （如被 List 持有）。Initial Mark 已发现、随后退出 `sched.all` 的 G，
  仍须经延迟扫描/新黑补扫处理其最新引用字段，不得因「已扫过」跳过。
- **扫描范围与 `kl_g_mark()` 完全一致**（vm.c 约 37–47 行），优先复用
  该回调，不在 Initial Mark / Remark / VERIFY 各自维护字段清单：

  | 字段 | 扫描方式 |
  |---|---|
  | `task.fn` / `task.group` | `gc_mark` |
  | `task.args[]` / `task.result` | `gc_mark_value` |
  | VM 栈（CallFrame 链、`max_call_args` 预留区） | `gc_mark_stack` |
  | ShadowStack | 随栈扫描 |
  | `ks->exc` | 非 GC 内存，不扫描 |

- **栈是可独立释放的存储**：G 完成后 args（malloc）释放、CallFrame /
  ShadowStack 清理、Region 回收且可能复用、`stack_base` 置 NULL
  （co_g.c 约 44–51、65–72、120–125 行）。`gray_dq` /
  `new_black_queue` **只保存对象指针**，禁止缓存跨阶段的
  `stack_base`、`CallFrame *`、`ShadowStack *`、`args` 地址；Remark 在
  STW 内重新读取当前字段，`stack_base == NULL` 时跳过栈，但仍扫描
  Task 其余有效引用。

### 3.4 黑色分配

`gc_alloc_block()` 按阶段决定初始颜色：`GC_DONE` 白色；`GC_CO_MARK` 黑色；
STW 阶段 mutator 已停、不会分配（保留现有 ASSERT 语义）。

- 黑色分配保证新对象本轮不被回收；「分配后立刻死亡」的对象活到下一轮
  （浮动垃圾），这是标准取舍。
- **黑色 ≠ 免屏障**：新黑对象写入指向旧白对象的引用仍必须记录。
- **黑色 ≠ 免补扫**：新黑对象没有经历「白→灰」，仅靠 Remark 遇到黑色跳过
  不能发现其子引用。并发期间新分配的含引用对象必须登记到**当前 P 的
  P-local NewBlackBuffer**（与 WBBuffer 同级，只有 owner P 写，不加锁）；
  STW-2 由 GC 统一收取汇总为 `new_black_queue` 强制补扫。v1 对所有
  `GC_KIND_VALUES` 和 `GC_KIND_OBJECT` 保守登记，`GC_KIND_BYTES` 无引用
  可不登记。后续若能证明具体类型无引用，再缩小登记范围。
- **并发创建新 G 同样适用**：`spawn_with_region()` 走 `gc_alloc`，
  `GC_CO_MARK` 期间黑色分配并登记 NewBlackBuffer；`task_type` 初始化、
  region 绑定、args 复制与 `add_g` 登记须满足 §3.4.1 分配-初始化-发布
  协议（无 safepoint 区间），其 Task 字段与栈由 STW-2 强制补扫（§3.3）。
- **两类 P-local buffer 生命周期不同，不得共用提交协议**：

  | 属性 | WBBuffer | NewBlackBuffer |
  |---|---|---|
  | 所有权 | P-local | P-local |
  | 存储方式 | 固定容量（256 指针） | 分块链表 |
  | 满时处理 | 先取新 buffer，再提交 filled 队列 | 追加本地新分块，不提交 |
  | GC 消费 | 并发标记循环中消费 | 仅 STW-2 统一收取 |
  | 资源耗尽 | `force_full` 完整回退 | `force_full` 完整回退 |

  NewBlackBuffer 用分块链表的原因：新黑登记频率与分配同量级，固定 256
  指针容量会导致频繁完整回退。分块同样用 malloc 的非 GC 内存；分块分配
  失败置 `force_full`，保留已登记分块，按 §3.1 完整回退。
- **`force_full` 置位后的新黑登记**：已确定放弃本轮 CMS 结果后，不再要求
  新增黑对象登记成功；已完成的登记保留至 STW 清理。普通对象仍按当前阶段
  分配（黑色），最终由完整回退统一复位、重新判定可达性（§2.3 回退等待窗口）。
- 对象头（含颜色）与 `_type` 必须先于任何对外可见的引用发布；
  native「先挂链再填充」的写法需审计纠正。
- `gc_alloc_perm*` 语义不变，并发期间照常允许（仅限有 P 线程；
  无 P 线程 CMS 周期内禁止，§3.4.1）。

#### 3.4.1 对象分配、初始化与发布协议

现有 `gc_alloc_block()` 只分配内存并初始化 GCHeader，不初始化对象
`_type`；而 `gc_scan()` 会直接访问 `tp->name` 与 `tp->_mark`。黑色分配
必须区分三个时间点：

| 时间点 | 必须满足的条件 |
|---|---|
| 分配完成 | GCHeader、初始颜色及新黑登记状态正确 |
| 可安全扫描 | `_type` 与 `_mark` 会访问的字段均为合法初始值 |
| 对外发布 | 满足对象自身初始化约束与写屏障协议 |

**对象可以尚未完成业务构造，但绝不能在尚不可安全扫描时响应 GC 停顿。**
具体规则：

1. **分配、登记、建立最小可扫描状态必须处于同一个无 safepoint 区间**：
   从 `gc_alloc_block()` 返回到 `_type` 及扫描相关字段初始化完成之间，
   不得响应 GC 停顿。否则可能出现「已登记 NewBlackBuffer、`_type` 尚未
   初始化」的对象在 Remark 被强制补扫，访问未初始化内存。
2. **禁止用跳过 `_type == NULL` 掩盖初始化问题**：补扫遇到未初始化对象
   说明发布协议被破坏，应断言失败而非静默跳过。
3. **分配慢路径可能跨越 GC 周期**：现有大对象路径在分配前可能调用
   `gc_collect()`（阻塞等待一整轮回收）。不得缓存进入分配函数时的阶段；
   必须在**最后一个可能触发 GC 或 safepoint 的操作之后**重新读取
   `gc.state`，再决定初始颜色与新黑登记。小对象、大对象路径均遵守。
   **分配重试协议**：`gc_collect()` 返回后重新检查空间；仍超过
   `gc.max_size` 按既有 OOM 策略 panic，不无限重试。内存压力请求经
   `force_full` 升级为完整 STW 回退（§3.1）：CMS 保留本轮新黑对象，
   合并普通周期可能释放不出空间，完整 STW 标记可重新判定其可达性。
4. **无 P 线程限制（v1 最小约束）**：无 P 线程不得在 CMS 周期内分配
   任何 GC 管理对象（**含 perm/root**，ASSERT 拦截），不引入全局备用
   NewBlackBuffer。永不回收不代表可以安全并发分配：`gc_alloc_block()`
   持 `gc.lock` 挂链，而 `gc_mark_roots()` 无锁遍历 `root_list`，且 STW
   只等待 `kl_p_count()` 个 mutator——无 P 线程不在停止集合内。分配许可：

   | 分配类型 | 有 P，GC_CO_MARK | 无 P，CMS 周期内 |
   |---|---|---|
   | 普通对象 | 允许，黑色分配 | 禁止 |
   | 大对象 | 允许，黑色分配 | 禁止 |
   | perm | 允许 | 禁止 |
   | root | 允许，遵守初始化协议 | 禁止 |

5. **无 P 线程不得调用 `gc_collect()`**：现有 `gc_collect()` 无条件
   `kl_enter_safepoint()` 增加 `gc.nstopped`，而 GC 等待目标是 P 的数量；
   无 P 线程参与计数会使 STW 提前完成（P1 仍在运行却被判全停）。v1
   禁止其在运行期直接调用；初始化、退出阶段的特殊调用单独审计，
   不能仅靠一次 `gc.state == GC_DONE` 判断保证安全。
6. **Span 所有权转移无 safepoint**：span 从 central 摘除到登记进
   `mc.cur[]`（`gc_span_get` → 赋值）、以及从 MCache 归还 central
   （`gc_span_put`）的区间内不得响应 GC 停顿——否则 span 既不在
   central 也不在 MCache，STW flush、VERIFY、回退复位与 Sweep 全部
   漏掉它。`gc_refill()` 允许在**归还完成后、重新取得 span 前**调用
   `gc_collect()`（现有顺序即如此，保持）。

**调用点审计结论**（R7/R18 收口，源码核对）：

| 审计项 | 结论 |
|---|---|
| 线程清单 | 全库仅两处 `pthread_create`：GC 线程（gc.c:996）与 M 线程（co_m.c:63，1:1 绑 P）；主 pthread 即 M0（有 P）。无后台 JIT / 后台加载线程 |
| `gc_collect()` 调用点 | 唯一外部调用 `src/modules/gc.c:121`（`gc.collect` builtin，有 P 的 G）；内部仅 gc_refill 与大对象路径。未发现无 P 线程直接调用 |
| 编译阶段 | `compile()` 先于 `run_klc`，`koala_initialize`（含 gc_init）只在 run_klc 内；parser/backend 无 gc_alloc。编译期不触 GC 堆 |
| 启动分配 | empty_str/bytes 走 perm 路径（同样查 trigger）；`test_proc.c` 有 worker 启动前批量建 G。参与者就绪前触发 GC 有死锁隐患，按 §3.1 启动策略 A 禁触发，待复现确认 |
| 退出 | 同步 ticket 先排空，`gc_stop` 时无进行中周期；静止条件提前到拆除前、重平衡窗口须固化（§3.1 退出窗口） |
| Module root 发布 | `kl_new_module` 先挂 root_list 再初始化，挂链→vector_init 直线无 safepoint；`atom()` 为 malloc 基不触发 GC；`module_mark` 只扫 `m->values` 且有 NULL 防护，半加载模块可安全扫描。属隐式不变量，新增 safepoint 须重审 |

结论：无 P 禁令与现有运行期代码相容，作为防御性 ASSERT 保留；
启动/退出窗口与 Module 发布窗口是需固化的隐式不变量。

### 3.5 三色分配、扫描、写屏障规则

把散见 §2、§3 的规则汇总为一张按阶段的总表（`GC_FULL` 默认模式全程 STW，
等同现状，不在此列）：

| 阶段 | 新对象分配 | 扫描规则 | 写屏障 |
|---|---|---|---|
| `GC_DONE` | 白色 | 无扫描 | 关闭（快路径一次原子 load 即返回） |
| `GC_MARK_ROOTS`（STW-1） | 不分配（mutator 已停） | 扫 `root_list` + 所有 G 的栈：白→灰入 `gray_dq`，不递归展开可变对象（§4.5） | 恢复世界**前**开启 |
| `GC_CO_MARK` | **黑色**；含引用新对象另入 P-local NewBlackBuffer | GC 线程独占：消费 filled 队列（白→灰入 `gray_dq`）+ **并发专用扫描入口**按规则 6 展开白名单对象；非白名单保持灰色留在 `gray_dq`（v1 白名单为空：仅消费屏障记录），不能直接复用会展开所有对象的现有 `gc_scan()` | 开启：写堆对象的新引用记入当前 P 的 WBBuffer，不判源色（`force_full` 置位后不再要求新增记录，§2.3） |
| `GC_REMARK`（STW-2） | 不分配 | 停稳后先查 `force_full`；强制收取全部 WBBuffer 与 NewBlackBuffer；**重扫**全部根 + 栈（绕过「非白跳过」）；强制补扫 `new_black_queue`；排空 `gray_dq` 至不动点（含延迟灰对象） | 进入即随阶段失效；既有记录强制收齐 |
| `GC_SWEEP`（与 Remark 同一次 STW） | 不分配 | 不扫描：白→释放、黑→白、`age++`（复用现有 `gc_sweep()`） | 关闭 |

**分配规则**（详见 §3.4）：

1. 初始颜色只由阶段决定：`GC_DONE` 白、`GC_CO_MARK` 黑；STW 阶段 mutator
   已停、不会分配（保留现有 ASSERT 语义）。
2. 黑色 ≠ 免屏障：新黑对象写入指向旧白对象的引用仍必须记录。
3. 黑色 ≠ 免补扫：并发期间新分配的含引用对象登记 P-local NewBlackBuffer，
   STW-2 收取后强制补扫；BYTES 无引用可不登记；记录耗尽走 `force_full` 回退。
4. 对象头（含颜色）与 `_type` 必须先于任何对外可见的引用发布。
5. perm/root 分配语义不变，并发期间照常允许（仅限有 P 线程，见规则 7）。
6. 分配慢路径可能触发 `gc_collect()` 跨越周期：最后一个可能触发 GC 或
   safepoint 的操作之后重新读取阶段，再决定初始颜色与新黑登记（§3.4.1）。
7. 无 P 线程不得在 CMS 周期内分配任何 GC 管理对象（含 perm/root），
   也不得调用 `gc_collect()` 参与 STW 计数（ASSERT，§3.4.1）。

**颜色字段所有权**（`GCHeader.color` 保持普通 `uint8_t`，不原子化，维持
16 字节布局）：① mutator 只能初始化**尚未发布对象**的颜色（白/黑分配），
不得改已发布对象颜色；② mutator 写屏障**不得读取已有对象颜色**（不判源色）；
③ 并发期间 GC 线程不得访问尚未完成初始化或尚未安全发布的对象（§3.4.1）。
颜色转移（白→灰、灰→黑、BYTES 白→黑、Sweep/回退复位）全部由 GC 线程执行。

**扫描规则**（三色语义见 §2 章首，保持现状不改）：

1. 颜色转移只由 GC 线程执行；屏障与 mutator 一律不改**已发布对象**的
   颜色（初始颜色赋值不属于颜色转移，见 §3.4）：

   | 场景 | 颜色转移 |
   |---|---|
   | 正常发现 | 白→灰（入队） |
   | 叶子对象 | 白→黑 |
   | 扫描完毕 | 灰→黑 |
   | 并发新分配 | 初始黑色（§3.4） |
   | 正常 Sweep | 黑→白 |
   | 完整回退 | 灰/黑→白（§3.1） |
   | 释放槽位 | 白→FREE |
2. `gc_mark_value` 幂等：非白跳过；例外是 Remark 对根与栈的强制重扫、
   对 `new_black_queue` 新黑对象的强制补扫；`gray_dq` 中的延迟灰对象在
   Remark 正常展开。
3. 栈写入无屏障 ⇒ 两次 STW 各完整扫一遍栈（CallFrame 链、VM 栈含
   `max_call_args` 预留区、ShadowStack 全部槽位）。
4. **并发扫描按 GC 块类型分类**（白名单见 §4.5 约束 1）：`GC_KIND_BYTES`
   直接白→黑；`GC_KIND_VALUES` **一律保持灰色留在 `gray_dq`，延迟到
   Remark**（List/Tuple 共用此类型，无法凭块类型区分可变性，TValue
   16 字节非原子）；`GC_KIND_OBJECT` 按显式类型白名单决定并发展开或
   保持灰色延迟，未知类型默认延迟。
   语言层 String/Bytes 对象**不是叶子**（展开底层 data），仅经审计后方可
   并发展开。
5. 真正的叶子块（`GC_KIND_BYTES`）在 `gc_mark` 中直接白→黑，不进灰队
   （现有行为，保持不变）；String/Bytes/Tuple 对象均有子引用，不得按
   无引用叶子处理。
6. **单灰队设计（不新增延迟队列）**：现有 `gc_scan()` 会直接展开灰对象，
   保留给 `GC_FULL` 与 STW 扫描（Remark 排空 `gray_dq` 也复用它）；
   CMS 并发路径使用独立扫描入口，**复用同一个 `gray_dq`**——白名单类型
   取出展开染黑，非白名单类型保持灰色放回队尾（单队列轮转，从一端取出、
   另一端放回），一轮完整轮转无可展开对象即结束本轮并发扫描（§3.1
   终止条件①）。v1 白名单为空时等价于**不展开灰队、仅消费屏障记录**。
   延迟对象靠自身灰色天然去重（`gc_mark` 非白跳过），不需要额外标志位、
   锁或内存分配；不得改变默认 full 路径的行为。
7. **年龄不变量（v1 实验前置条件）**：`age_threshold` 恒 255，普通对象
   年龄 0 起、递增到 254 饱和，perm/root 恒 255；连续存活多轮的普通对象
   仍参与正常标记。开启分代（阈值 < 255）后不得复用本 CMS 协议。

**写屏障规则**（详见 §2.2 / §2.3）：

1. 只记录**新引用的目标指针**，不判源色、不在屏障里改目标颜色。
2. 引用提取与过滤与 `gc_mark_value` 一致：`is_ref` 及 `is_intf` 且
   `tp_is_ref_type` 均提取 `val->obj`，再过滤 NULL、perm/root、type
   对象（§2.2 统一引用提取语义）。
3. 先完成存储、再记录新目标；store 与记录必须在**同一个无 safepoint 区间**
   内完成（中间不得响应 GC 停顿），否则 Remark 重扫也兜不住（§2.2）。
4. 栈写入无屏障（VM 寄存器写入频率过高）。
5. 不允许丢记录；WBBuffer 满必须提交、STW-2 必须收取全部记录；G yield /
   park / 迁移无需提交（普通上下文 flush 仅可选优化）；信号上下文不 flush
   （§2.3、§4.5 约束 3）。
6. v1 仅 List/Dict/用户自定义 class 接入屏障，其他对象写入路径保持原样、不记录，
   可变对象延迟到 Remark 扫描，由 Remark 完成可达闭包；VERIFY 独立检查漏标，
   不参与标记修复与回收决策（实验边界，见 §4、§5）。
7. **复合结构提交的无 safepoint 边界**：Dict 插入/覆盖、rehash 原地紧凑、
   indices 重建、计数/version 更新是多字段共同维护，单槽原子性不足以定义
   结构发布。hash 计算与用户相等比较允许 safepoint；**lookup 完成后到
   key/value 写入、屏障记录、indices/计数/version 更新完成的结构提交区间
   必须全程无 safepoint**；rehash 紧凑与索引重建、clear（fini+init）同理，
   结构恢复一致后才允许 safepoint。不为此引入额外的 Dict 全局锁（§4.3）。

## 4. List / Dict / Class 写屏障实验

### 4.1 为什么选这三个

它们恰好代表三种不同的引用管理方式：

- **List**：`_list_mark()` 只标记 `list->array`；底层 TValue 数组由
  `gc_alloc_values()` 分配，GC 负责扫描数组内容。
  屏障重点：**元素写入 + 底层数组替换 + 切片共享别名**。
- **Dict**：`dict_mark()` 直接遍历 `map.entries`，对每个 live entry 的
  key/value 执行 `gc_mark_value`。屏障重点：**entry 写入 + rehash 原地紧凑**。
- **用户自定义 class（InstObject）**：字段**内联在对象块内**
  （`OBJECT_HEAD + TValue fields[0]`，`kl_new_instance()` 按字段数一次性
  `gc_alloc`），`instance_mark()` 顺序扫描 `_nfields` 个字段。
  字段数在类定义时固定，**无独立底层存储、无扩容/rehash/搬迁**。
  屏障重点：**单字段写入（`OP_SET_FIELD`，解释器 + JIT 两条路径）**。
  **范围限定**：屏障存储契约是**标准布局**——`OBJECT_HEAD + 内联
  TValue fields[]`。满足者有两类：纯 koala 类（`objsize == 0`，
  `kl_new_instance()` 按字段数推导 `sizeof(InstObject) + nfields *
  sizeof(TValue)`）；刻意镜像标准布局的 native 绑定类（如 `fs.Path`
  绑定 `path_type`，`objsize = sizeof(PathObject)` 恰为标准尺寸）。
  **`objsize` 只是分配尺寸的显式覆盖，不描述布局**，`objsize > 0`
  不等于非标准布局，不能据它做运行时断言。真正排除的是**自定义
  布局**：`tp->_alloc` 自定义分配器路径，以及不镜像标准布局的
  native 结构（List/Str 等，它们本就不接收 `OP_SET_FIELD`）。
  `instance_mark()` 扫描全部 `_nfields`，**构造期间未赋值字段也必须
  处于可安全扫描状态**。

其他对象（Module 全局、Set、Task 字段、native 模块、类静态成员等）
第一版**不接入屏障**，写入路径保持原样。

### 4.2 List 审计清单（src/objects/listobj.c）

已对照源码按六类划分。**底层数组可被多个 List 共享**（切片
`sub->array = list->array`，约 404 行），不得假设一个数组只有一个所有者。

**1）单元素写入**

| 操作 | 现有实现要点 | 屏障 |
|---|---|---|
| append / insert | memmove 腾位 + 写新元素 | 新元素 `gc_wb_store` |
| set（`OP_SEQ_SET*`） | 单元素覆盖 | `gc_wb_store` |
| 共享切片别名写入 | 同一底层数组 | 同样 `gc_wb_store`，不因别名免除 |
| 非连续切片复制（约 426/430 行） | 逐元素写入新数组 | 逐元素 `gc_wb_store` |
| extend 迭代路径 | 逐元素写入 | `gc_wb_store`；Range 整数元素无引用记录 |

**2）批量复制与重叠移动**

| 操作 | 现有实现要点 | 屏障 |
|---|---|---|
| extend（List/Tuple 源） | 跨容器 memcpy | `gc_wb_copy` |
| 切片赋值（约 485/519 行） | memmove，源目标可能重叠 | `gc_wb_move`，记录移动完成后的目标区间 |
| reverse（约 686–690 行） | 原数组两两交换，纯重排 | 无需屏障（豁免规则 5） |
| sort 回写（约 798 行） | malloc 临时数组归并 + memcpy 回写，含用户比较回调 | v1 保守 `gc_wb_copy`；比较回调期间的 GC 安全性单独审计 |

**3）扩容与底层数组发布**

| 操作 | 现有实现要点 | 屏障 |
|---|---|---|
| 扩容 | `gc_alloc_values` 新数组 + memcpy + 替换 `list->array` | `gc_wb_copy` + `gc_wb_store_ptr` |
| 切片共享数组（约 404 行） | `sub->array = list->array` | `gc_wb_store_ptr` |
| 切片发布新数组（约 438 行） | `sub->array = arr` | `gc_wb_store_ptr` |

共享后扩容：新旧数组分别维护可达性——旧数组由仍然可达的其他别名在
Remark 扫描其 `list->array` 字段时发现（**不依赖历史屏障记录**：切片可能
在 CMS 周期开始前创建，当时屏障关闭），新数组由指针屏障记录。

**VALUES 扫描范围**：现有 `gc_scan()` 按 GC 块大小遍历全部槽位
（`hdr->size / sizeof(TValue)`），不是 List 的逻辑窗口（`start/end`）。
CMS Remark 与 VERIFY 保持相同的全数组扫描语义；即使只有切片存活，
整个底层数组仍被扫描；v1 不引入切片级精确存活分析。

**4）构造与 native 初始化**

| 操作 | 现有实现要点 | 屏障 |
|---|---|---|
| 拼接结果初始化（约 820–821 行） | 两次 memcpy | `gc_wb_copy` |
| 构造参数批量复制（约 838 行） | memcpy args | `gc_wb_copy` |
| native 批量构造（约 904 行） | memcpy items | `gc_wb_copy` |
| perm 数组构造（约 920–921 行） | `gc_alloc_perm_values` + memcpy | 无需屏障：不可变常量模板，元素只能是非引用值或 perm 对象，**禁止持有普通 GC 对象引用**，构造时验证该约束 |

perm List 是常量池模板（源码注释：只复制读取、从不修改），标记与 VERIFY
均跳过 perm；若违规持有普通 GC 引用，两者都无法发现，必须在构造时拒绝。

**5）删除、纯重排与屏障豁免**

**同一 GC 数组内部的纯重排、腾位及删除，不引入该数组原先不存在的引用**，
可免除插入屏障（v1 可变数组延迟到 Remark 扫描，不得假定其已被扫描）；
跨数组复制与外部新引用写入仍必须屏障。clear / 数组置 NULL 无需屏障。

**6）记录级验收**

上述路径必须逐一被 §5.1 屏障单元测试覆盖。**新黑对象强制补扫不能替代
写屏障**——漏记时 VERIFY 仍可能通过，但不能证明屏障实现完整。

### 4.3 Dict 审计清单（src/objects/dictobj.c + src/objects/dictmap.c）

存储事实（已对照源码）：Dict 内嵌 `DictMap`，entries 是**普通 malloc/realloc**
的 `DictMapEntry {hash, key, value}` 数组（非 GC 块），indices 是 int32
索引表（无引用）。rehash（`dictmap_resize`）是 live entry 的**原地紧凑**
（`entries[n] = *e`，仅 `n != i` 时实际搬迁）+ 可选 realloc 增缩容，
不是新表搬迁。

**统一屏障入口**：屏障统一接在底层物理写入点，Dict 上层方法不重复记录——
`dictmap_set`（新增/覆盖）、`dictmap_resize`（live entry 搬迁）、
`dictmap_del`（删除及可能触发的缩容）。注意 `setdefault()`
（dictobj.c 约 386–394 行）直接调用 `dictmap_set`、不经过 `_dict_insert()`，
统一入口天然覆盖，避免漏记与重复记录。

| 操作 | 屏障 |
|---|---|
| 插入新 key/value（`dictmap_set` 新 entry，约 208–215 行） | key、value 两槽各 `gc_wb_store` |
| 更新已有 value（原地覆盖，约 193 行） | `gc_wb_store`（仅记录新 value） |
| setdefault 命中已有 key | 无写入，零记录 |
| 删除（tombstone，key/value 置 `no_value`） | 无需屏障（插入屏障不管删除，Remark 兜底） |
| 删除触发缩容（约 242–244 行可能调 `dictmap_resize`） | 删除本身零记录；搬迁按 rehash 规则处理，不能整体按「删除」豁免 |
| rehash 原地紧凑（**仅 `n != i` 实际搬迁的 entry**） | hash 单独复制；key、value 各 `gc_wb_store`（两个独立结构体成员，**非连续 TValue 数组**，不能按 `gc_wb_copy(…, 2)` 处理）；原位保留的 entry 与 tombstone 零记录 |
| realloc 增缩容 / indices 重建 | 无引用写入，无需屏障；但 realloc 立即 free 旧存储，**禁止并发扫描 entries**（v1 已延迟到 Remark，§4.5） |
| clear（`dictmap_fini` + `dictmap_init`，约 155–156 行） | 不引入新引用，无需屏障；已提交的 WBBuffer 记录不撤销（允许保守过标记）；禁止并发扫描已释放的 entries |

**用户回调与重入边界**（源码审计发现的潜在缺陷，实现步骤 7 前需确认）：

- `kl_call_hash()` / `m->equal()` 可执行用户代码，触发 GC、修改字典甚至
  resize/realloc/clear。`dictmap_lookup` 已有 version restart 保护；但
  dict 合并/拷贝（dictobj.c 约 249–252、322–325 行）把 `&entry->key/value`
  直接传给 `_dict_insert`，**entry 内部地址跨越用户回调**，回调若修改源
  Dict 则地址可能失效——这是现有运行时的潜在缺陷，不限于 CMS。
- v1 要求：entry 内部地址不得未经保护跨越用户回调；回调前复制 key/value
  并保证临时引用在 GC 期间可达（TValue 用 `kl_gc_protect_value`，
  原生对象指针用 `kl_gc_protect`，§4.5 约束 8）；回调后重新验证迭代/
  查找状态。**写屏障不解决原生指针生命周期与临时引用保护**。
- 结构提交边界：hash 计算与用户相等比较允许 safepoint；lookup 完成后到
  key/value 写入、屏障记录、indices/计数/version 更新完成全程无 safepoint
  （§3.5 规则 7）；rehash 紧凑与索引重建同理。

### 4.4 Class 审计清单（src/objects/typeobj.c + OP_SET_FIELD）

| 操作 | 现有实现要点 | 屏障 |
|---|---|---|
| `obj.field = x`（`OP_SET_FIELD`，vm_ops.h） | 单 TValue 覆盖：`inst->fields[off] = regs[rs]` | `gc_wb_store` |
| JIT 编译的字段写入（`src/jit/jit.c` `emit_set_field`） | 现为两次直接 64 位 store（tag/payload） | 改为统一 helper `kl_jit_set_field` → `gc_wb_store` |
| 构造初始化（`OP_NEW` 后逐字段赋值） | 字段写入同样走 `OP_SET_FIELD` | 天然被同一屏障覆盖（黑色 ≠ 免屏障） |
| 字段读取（`OP_GET_FIELD`） | 只读 | 无需屏障 |
| 类静态成员 / Module 全局 | 不属于实例字段 | v1 不接入，Remark 兜底 |

与 List/Dict 的关键差异：

- 字段内联在**同一个 GC 块**内、数量固定，**没有存储替换/扩容/搬迁**——
  只需单槽 `gc_wb_store`，用不到 `gc_wb_copy` / `gc_wb_move` / `gc_wb_store_ptr`，
  也没有批量 memmove/memcpy 路径。
- 扫描策略与 List/Dict 一致：并发标记期间置灰后留在 `gray_dq` 不并发
  展开，Remark 统一扫描——TValue 16 字节非原子的撕裂读问题同样存在；
  但没有旧存储生命周期问题，是三者中最简单的并发扫描候选，
  留待实验通过后优先放开。
- 审计注意：native 代码若直接写 `InstObject->fields[]`（绕过 `OP_SET_FIELD`），
  必须同样接 `gc_wb_store`；v1 实验范围内未发现此类路径，新增时按此规则处理。

**JIT 写屏障协议**（v1 采用统一 helper 方案）：

```text
OP_SET_FIELD
    ├── Interpreter → gc_wb_store
    └── JIT → kl_jit_set_field → gc_wb_store
```

- helper 负责：解析接收对象与字段偏移、取得完整源 TValue、调用统一
  `gc_wb_store()`，保证 store 与记录之间无 safepoint；**禁止保留原直接
  store 后再调用执行存储的 `gc_wb_store`**（重复写入）。
- **寄存器缓存**：`OP_SET_FIELD` 保持非 `rc_aware`——调用前 `rc_flush`
  已写回并失效缓存（jit.c 约 2879–2886 行），helper 参数从已同步的 VM
  寄存器读取，调用后不复用失效缓存；不新增缓存协议。
- **调用约定**：复用 `emit_call_abs()`（self_only 函数先设置
  `ks->stack_top`），栈对齐遵循现有 JIT helper ABI。
- **性能取舍**：v1 始终调用 helper（实现简单、语义统一），默认 FULL
  模式的额外调用成本由基准测试量化；内联开关检查 + 开启时调 helper
  是后续优化方向。

### 4.5 实验的安全边界

由于其他对象未接屏障，实验模式**不能直接用于任意程序的并发回收**。九条约束：

1. **扫描策略（显式封闭的并发扫描白名单）**：并发阶段按 GC 块类型分类——
   `GC_KIND_BYTES` 直接染黑；`GC_KIND_VALUES` 全部保持灰色留在 `gray_dq`；
   `GC_KIND_OBJECT` 仅对**显式类型白名单**并发展开，其余（含未接屏障的
   Module、Set、Task、List/Dict/类实例及一切未知新增类型）一律保持灰色
   延迟，Remark（STW）统一扫描。延迟对象复用 `gray_dq`，**不新增独立
   延迟队列**（§3.5 规则 6）。白名单采用类型身份判断，不按
   名称字符串、不按是否接屏障、不按语言层不可变属性自动放行；v1 候选仅
   String、Bytes（须先审计其 data 指针发布后不变且安全发布），审计未完成
   时白名单为空（仅 BYTES 直接染黑）。这避开 TValue 撕裂读（16 字节非原子）
   与扩容替换旧存储的生命周期问题。**并发 `_mark` 回调契约**：只读经审计的
   稳定字段、只经 GC 标记接口提交子引用；不调用用户代码、不分配 GC 对象、
   不调用 `gc_collect()`、不进入 mutator safepoint、不依赖 `__ks()`、不修改
   被扫描对象、不持 WBBuffer 队列锁执行。真正的可变对象并发扫描（存储指针
   原子发布 + 旧存储延迟释放）留待实验通过后，类实例（固定内联字段、无存储
   替换）是优先放开候选。
2. **结果校验（强制，不是可选项）**：实验模式先让并发标记 + 屏障算出结果，
   Remark 内用独立的 STW 全量标记校验（§5.1）。**VERIFY 是只读校验器，
   不参与回收决策**：它不改对象颜色，实际释放仍由现有 `gc_sweep()` 按
   **CMS 颜色**执行（黑色分配的对象即使 VERIFY 判不可达也保留）。
   **以运行模式决定是否执行 VERIFY**：FULL 不执行；CMS 正常周期执行；
   CMS 完整 STW 回退后仍执行（验证重新标记结果，§3.1）。
   判定规则——验收标准是**漏标为零且零残留灰色**，不是两次标记完全一致：

   | CMS 标记 | VERIFY 可达性 | 判定与处理 |
   |---|---|---|
   | 黑 | 可达 | 正确，保留 |
   | 白 | 可达 | **漏标：记录证据并 panic，禁止进入 Sweep** |
   | 黑 | 不可达 | 多标（黑色分配的浮动垃圾），允许，保留 |
   | 白 | 不可达 | 正确，回收 |
   | 灰 | 可达 | 标记闭包未完成，panic，禁止进入 Sweep |
   | 灰 | 不可达 | 标记状态异常，panic，禁止进入 Sweep |

   漏标证据（对象地址、类型、疑似遗漏的写入路径）记录下来，作为屏障缺口的
   分析材料；多标只统计数量，不视为缺陷。
3. **WBBuffer 的信号安全**：safepoint 慢路径运行在 SIGSEGV 信号上下文，
   可能与被中断的普通路径持有同一把锁（如 buffer 满提交时），普通
   `pthread_mutex_lock` / malloc 有死锁与重入风险。v1 规定：**信号路径不做
   flush**；mutator 停在 safepoint 后，由 GC 线程在 STW 内直接收取各 P 的
   未满 buffer（owner 已停，停止协议建立 happens-before）。普通上下文
   （G 阻塞/让出等）可选 flush，仅减少记录滞留，正确性不依赖；公共
   `kl_enter_safepoint()` 同时被信号慢路径调用，**不得在其中直接 flush**。
   WBBuffer 队列锁禁止嵌套（§2.3）：持锁期间不得 `gc_collect`/poll/取
   `gc.lock`/取分配器锁/malloc/回调/等停。
4. **回收请求协调**：`GC_CO_MARK` 期间 mutator 再次调用 `gc_collect()`
   只登记 ticket、等待本轮完成，**不嵌套启动新周期**。实现要点：现有
   `gc_thread_main()` 在周期开始保存 `target = gc.requests`、结束
   `gc.done = target`，并发期间新登记的 ticket 不被本轮覆盖，会额外触发
   一整轮回收；且现有顺序是 `gc_do_collect()` → `gc_start_world()` →
   加锁更新 `gc.done`，若在恢复世界后才取快照，会把**恢复世界后新提交的
   请求**错误并入已结束的周期。v1 规定：**ticket 截止值在 STW-2 停稳后、
   恢复世界之前**，在 `gc.lock` 内读取 `gc.requests` 确定；恢复世界后
   加锁以 `gc.done = 截止值` 更新并 broadcast。截止值之前登记的 ticket
   合并进本轮，之后的新请求归下一轮。`force_full` 或内存压力则放弃本轮
   并发结果，按 §3.1 完整回退协议兜底。补充三点：
   - **请求分类**：普通 trigger 与显式 `gc.collect` 合并本轮；内存压力
     请求经 `force_full` 升级完整 STW 回退并记录原因统计（§3.1），
     不新增 GC 阶段。
   - **v1 保留同步请求机制**：发起 `gc_collect()` 的 P 登记 ticket 后
     进入 safepoint 等待整轮完成，**不参与本轮并发执行**；单 P 时 CMS
     退化为无并发 mutator 的回收（预期行为，非死锁），并发实验至少
     使用 2 个 P。异步 trigger 留待下一版本。
   - **完成结果语义（每 P 一个同步请求结果槽）**：`gc_collect()` 返回
     所属周期的释放量。现有读共享 `gc.stats.last.freed` 不安全——下一轮
     开始（gc.c:651）清零 last，而等待者醒来后（gc.c:869）才读取，可能
     读到错误周期。v1 利用「每 P 同时最多一个未完成同步请求」的约束，
     为每个 P 设一个结果槽（空间 $O(P)$）：发起请求时登记 ticket；GC
     统一收尾时向本轮截止值覆盖的各请求槽写入释放量；在 `gc.lock` 内
     发布完成状态并 broadcast；等待者读取**自己的结果槽**而非共享 last；
     结果被消费前不得覆盖。不引入历史周期结果队列，也不要求等待所有
     请求者确认后才启动下一轮。正常 CMS 与完整 STW 回退均返回**实际
     执行 Sweep 的释放量**，不返回被放弃的并发标记统计。
    - **恢复同步前置**：等待者经 `gc.lock` 恢复后、首次分配/写屏障前必须
      建立对 `gc.state` 的 acquire 观察（§3.1 恢复同步证明）；单独一次
      acquire load 不能替代完整的恢复同步证明，该项为步骤 10 前置审计。
5. **并发标记终止与扫描复用边界**：进入 STW-2 有两类条件——无可并发
   展开的工作且 filled 队列空（正常；v1 白名单为空时等价于 filled 队列空，
   `gray_dq` 延迟灰对象不阻塞终止），或 `force_full` 已置位（提前结束，
   不要求排空）。两者都只触发 STW-2，不代表所有 P-local 记录已消费，
   更不代表标记闭包完成。并发路径必须使用白名单扫描入口（单灰队轮转，
   §3.5 规则 6）；现有 `gc_scan()` 保留给 `GC_FULL` 和 STW 扫描，
   避免在并发阶段展开未接屏障的可变对象。
6. **P 级所有权与同步边界**：WBBuffer / NewBlackBuffer 只有 owner P 写
   （M 与 P 1:1 绑定，G 迁移不转移 buffer 所有权）；跨线程交接只发生在
   filled 队列提交与 STW 收取两处，靠「锁 + 队列」/停止协议建立
   happens-before；GC 线程不得在 mutator 运行期间读取其未满 buffer，
   也不得替 owner P 追加或修改记录。队列锁只保护摘取/归还/所有权交接，
   GC 线程先摘 buffer 释放锁再扫描；不得持 `gc.lock` 等 P 停稳（§2.3）。
   对象颜色所有权见 §3.5（mutator 只初始化未发布对象颜色、屏障不读源色）。
7. **无 P 线程与 STW 参与者边界**：STW 停止集合只包含 `kl_p_count()`
   个有 P mutator，无 P 线程不在停止协议内。CMS 周期内无 P 线程不得
   分配任何 GC 管理对象（含 perm/root），不得调用 `gc_collect()` 参与
   `gc.nstopped` 计数（§3.4.1 规则 4、5）；初始化/退出阶段的特殊调用
   单独审计。
8. **用户回调与临时引用保护**：hash/eq/sort 比较等用户回调可触发 GC、
   重入修改容器。原生存储（Dict entries、sort 临时数组）的内部地址不得
   未经保护跨越回调；回调前复制并保护临时引用，回调后重新验证状态。
   保护接口按类型选择：`kl_gc_protect` 注册原生指针局部变量的**地址**
   （ShadowStack 槽位按 `Object **` 处理，gc.c 约 445–448 行），后续赋值
   自动生效；可保护 GC Object 指针及 **GC VALUES/BYTES 块首指针**（现有
   Tuple 构造即保护 `TValue *values`），但**不得注册 malloc 原生数组或
   GC 块内部元素地址**。`kl_gc_protect_value` 是**快照保护**：先提取当前
   TValue 的对象引用再注册独立临时变量，**后续对该 TValue 的赋值不会自动
   更新保护对象**，引用变化后须重新保护；它正确区分接口包装的引用与非引用，
   **不得把 TValue 地址当 `Object **` 注册**。写屏障只解决引用记录，不解决
   指针生命周期与临时引用可达性（§4.3）。
9. **调度器根集合与 G 存储生命周期**：根枚举只经 `kl_p_mark()`
   （`sched.all`），已完成 Task 不是根、靠普通引用图判定可达；G 对象、
   Task、栈是三种不同生命周期，标记队列只存 G 对象指针，不得缓存
   跨阶段的原生存储地址（§3.3）。

## 5. 正确性验证与测试用例

### 5.1 STW 验证标记（VERIFY，CMS 模式强制）

Remark 结束、sweep 开始前（仍在 STW 内）。**CMS v1 在 Debug / Release /
ASAN 全部构建强制启用 VERIFY**；仅阶段测试钩子限定测试构建。
**以运行模式决定是否执行 VERIFY**（而非仅看当前标记阶段）：

| 运行模式 | 实际标记算法 | VERIFY |
|---|---|---|
| FULL | 完整 STW | 否 |
| CMS | 正常 CMS | 是 |
| CMS | 完整 STW 回退 | 是（验证重新标记结果） |

回退路径的 VERIFY 必须验证**重新标记后的结果**，不得验证已放弃的并发标记
结果；若 VERIFY 自身资源耗尽仍按既有设计 panic，不再递归回退。
**v1 不提供关闭 VERIFY 的环境变量**：CMS 模式下 VERIFY 是内部强制阶段，
不存在 `KOALA_GC_VERIFY=0` 之类的绕过开关（现有 gc.c 只读 `KOALA_GC`
与 `KOALA_GC_MAX`）。`KOALA_GC_VERIFY=1` 在 FULL 模式启用同样验证仅作
后续诊断方向，不作 v1 承诺。

#### 5.1.1 遍历模式与现有 `_mark` 复用

现有对象扫描回调直接调用标记函数（List `gc_mark(list->array)`、Dict
`gc_mark_value(&entry->key/value)`、Class `gc_mark_value(&inst->fields[i])`，
Module、String 同理），而 `gc_mark()` 会检查并修改颜色：非白过滤会使
VERIFY 在黑色父对象处停止，发现不了漏标的子引用；直接展开又会把白色
子对象染灰，污染 CMS 标记结果。两种方案：

| 方案 | 改动量 | 评价 |
|---|---|---|
| 修改全部 `_mark`，传入 Visitor | 大 | 长期架构更清晰，v1 不做 |
| GC 线程增加 VERIFY 遍历模式 | 小 | **v1 采用** |

保留现有 `_mark` 接口不变，**分流点唯一设在 `gc_mark`**：`gc_mark_value`
先做统一 TValue 引用提取（§2.2），再委托 `gc_mark`，不重复分流。
`gc_mark` 内先做 NULL / FREE（color 0）合法性检查（FREE 引用属悬垂，
两模式均 panic），随后分流：VERIFY 分支**绕过 age 过滤、颜色过滤与
BYTES 染黑**，只查询/更新独立 visited 集合，不修改对象颜色。root 对象
经 `gc_mark_roots()` 直接展开（强制扫描子引用），不依赖普通标记入口。
遍历模式为 GC 线程独占（STW 内），无并发访问。

**分流标志实现边界与成本**：标志为 GC 线程私有普通字段（GC 线程遍历前
自行设置，mutator 从不读写）→ 无需原子、无缓存行 bouncing。FULL 模式
恒 MARK，分支预测近乎完美，成本 ≈ 每次 mark 调用一次 load + branch；
验收须含 FULL 模式标记吞吐基准对照（分流引入前后无明显回退）。

```mermaid
%%{init: {"look": "classic", "flowchart": {"look": "classic", "useMaxWidth": false}, "themeVariables": {"fontSize": "15px", "lineColor": "#6ea8fe", "primaryColor": "transparent", "mainBkg": "transparent", "clusterBkg": "transparent", "clusterBorder": "#7d9bc1", "nodeBorder": "#7d9bc1", "textColor": "#ffffff", "edgeLabelBackground": "transparent"}}}%%
flowchart TD
    A[对象 _mark] --> V[gc_mark_value: 统一引用提取]
    V --> B[gc_mark: NULL/FREE 检查]
    A --> B
    B --> C{遍历模式}
    C -->|MARK| D[age/颜色过滤 + 三色标记]
    C -->|VERIFY| E[绕过过滤, 独立 visited]
    D --> F[gray_dq]
    E --> G[verify_dq]
```

VERIFY 与现有标记保持相同的根集合与遍历语义，避免误报：

| 对象类型 | VERIFY 行为 |
|---|---|
| 普通 GC 对象 | 独立 visited 集合遍历并检查颜色 |
| root 对象 | 强制扫描子引用，不检查自身颜色 |
| 普通 perm 对象 | 保持现有不扫描语义 |
| type 对象 | 保持现有过滤语义 |
| BYTES | 检查可达性，不展开子引用 |
| VALUES 数组 | 按 GC 块大小遍历全部槽位，不按 List `start/end` 窗口缩小（§4.2） |
| 接口包装 TValue | 按 §2.2 统一语义提取引用；非引用包装不展开 |

**验证能力边界**：VERIFY 与 MARK 复用同一引用提取逻辑（§2.2），它验证
的是 **CMS 与完整标记的一致性**，不能证明共享提取逻辑本身正确——两者
若同时漏识别某类接口引用，结果仍会一致。**三类正确性验证**（与 §5.1.4
的五级实施验收 L1–L5 是不同维度：前者按检查内容分类，后者按实施进度交付）：

| 验证层 | 检查内容 |
|---|---|
| 引用识别单元测试 | TValue 是否提取出正确的 GC 指针（含接口包装引用/非引用） |
| 屏障记录测试 | 写入是否生成正确的目标记录 |
| VERIFY 集成测试 | CMS 是否形成完整可达闭包 |

不为 VERIFY 单独实现另一套 TValue 解析器（v1 范围控制）。

#### 5.1.2 独立 visited、工作队列与来源链

| 数据结构 | 用途 |
|---|---|
| `verify_visited` | 去重、判断可达性（bitmap/hash，不复用对象颜色做去重） |
| `verify_dq` | 待扫描对象，迭代遍历，不依赖递归调用栈 |
| `verify_parent` | 记录引用来源链，漏标时输出证据 |

禁止复用 `gray_dq`、`new_black_queue`；VERIFY 前后这些
队列与全部对象颜色必须完全不变。从全部根完整遍历：root_list +
`sched.all` 中 G 对象及其 Task 字段/栈（语义与 §3.3 一致；**不得把
已完成 Task 无条件当作根**，其可达性由普通引用图决定）。发现可达
白块立即 panic：输出地址、类型、引用来源链，**禁止进入 sweep**。

#### 5.1.3 全堆对照与终态判定

根遍历只能发现可达对象；多标统计需要额外的全堆对照（仍然只读）：

1. 遍历普通 arena span 的已分配槽位（**仅 `i < s->bump`，FREE（color 0）
   跳过**，与 Sweep/回退复位的槽位边界一致）与 `gc.large_list`。
   **枚举范围**：`central[sc].partial` 与 `central[sc].full`（全部 P 的
   `mc.cur[]` 已归还，ASSERT）+ `gc.large_list`；`empty_ready` /
   `empty_released`（无已分配对象）与 `perm_list` 不遍历；`root_list`
   作为根扫描，不参与普通颜色复位。VERIFY 与回退复位可共享只读枚举
   基础设施；Sweep 保持独立的释放与 span 重分类逻辑。
2. 排除 FREE、perm、root。
3. 对照颜色与 `verify_visited`：黑但不可达计为浮动垃圾（允许，保留）；
   白且不可达正确回收；sweep 仍按 CMS 颜色执行（§4.5 约束 2）。
4. **零残留灰色**：任何灰色对象（无论可达与否）都说明标记闭包未完成
   或状态异常，panic，禁止进入 Sweep。

进入 Sweep 的必要条件：**漏标为零且零残留灰色**，不是两次标记完全一致。

#### 5.1.4 资源管理与失败策略

- VERIFY 的 visited、工作队列、来源链全部使用 malloc 的非 GC 内存，
  **禁止调用 `gc_alloc()`**，不得在 STW 内递归触发 GC。
- 资源耗尽直接 panic 终止实验周期；禁止跳过 VERIFY 后按未经验证的
  CMS 结果 Sweep。v1 以正确性为目标，不为 VERIFY 引入额外回退协议。

配套阶段钩子（仅测试构建）：允许把 GC 停在指定阶段、单步推进，
精确构造「扫描前/后写入」的交错，而不是靠随机压力碰运气。

**屏障记录级独立验证**：所有可变对象都延迟到 Remark 扫描时，Remark 可能
直接发现最新引用，即使屏障漏记，最终 VERIFY 仍可能通过。因此「漏标为零」
只能证明本次 GC 集成结果正确，**不能单独证明写屏障实现正确**。**五级实施
验收（L1–L5）**按实施进度交付，每层不得依赖尚未实现的后续步骤（与 §5.1.1
三类正确性验证是不同维度）：

| 层次 | 最早可执行步骤 | 验证内容 |
|---|---|---|
| L1 写入记录 | 3 | 目标、数量、过滤、提交（直接查 WBBuffer） |
| L2 对象路径 | 5–7 | 真实 Class/List/Dict 写入正确接入屏障 |
| L3 标记闭包 | 8 | 屏障消费、延迟扫描、Remark 形成可达闭包 |
| L4 完整模拟周期 | 9 | 黑色分配、新黑补扫、回退、VERIFY（仍 STW） |
| L5 真实并发周期 | 10 | 多 P 并发交错与完整正确性 |

屏障单元测试（L1）直接检查 WBBuffer 记录，不依赖对象最终是否存活；至少
覆盖单槽、批量、非引用过滤、buffer 满提交、Class 解释器/JIT 等价、Dict
key/value 双槽，以及屏障关闭时零记录。步骤 5–7 独立验收 L1/L2，完整集成
验收（L3–L5）留到步骤 8–10。

#### 5.1.5 测试入口与模拟执行边界

现有 `gc_init()` 中 `KOALA_GC=cms` 仅打印提示并回退 FULL，因此步骤 1–9
若只跑默认回归，新增 CMS 逻辑可能根本未被执行。v1 区分两类入口：

| 步骤 | 正常运行 | 测试构建 |
|---|---|---|
| 0 | FULL | FULL |
| 1–3 | FULL | 阶段模拟及屏障独立测试 |
| 4–7 | FULL | VERIFY 与对象写入路径测试 |
| 8 | FULL | STW 标记闭包模拟 |
| 9 | FULL | 完整 CMS 周期模拟（仍不恢复 mutator） |
| 10A | FULL | 并发安全前置验证（仍 STW） |
| 10B–11 | FULL / CMS | 真正并发 CMS + VERIFY |

测试入口要求：仅测试构建可用；不新增公开 GC 模式、不新增用户可见环境
变量；不绕过正式 CMS 的 VERIFY；模拟执行结果不视为真实并发验证。沿用
现有 `test_gc.c` / `test_gc_shadowstack.c` 直接编译 `gc.c` 的组织方式。
**模拟不得在 GC 线程冒充普通 mutator 走完整分配路径，也不得为测试破坏
STW 所有权协议。**

#### 5.1.6 VERIFY 独立输入（步骤 4）

步骤 4 实现 VERIFY 时尚无真正 CMS 标记闭包，须以 C 级测试人工构造对象图
与颜色状态独立验证（现有 `test_gc.c` 的 Node/Holder 具备基础）：

| 人工构造状态 | VERIFY 预期 |
|---|---|
| 可达对象全黑 | 通过 |
| 可达对象为白 | 漏标，禁止 Sweep |
| 不可达对象为黑 | 多标，允许 |
| 存在灰色对象 | 禁止 Sweep |
| FREE 槽位被引用 | panic |
| VALUES 内部引用漏标 | 检出 |
| 大对象子引用漏标 | 检出 |
| VERIFY 资源耗尽 | panic |
| 循环引用 | 正确终止 |

### 5.2 测试用例

**构建模式矩阵与 CMS 执行证据**：现有回归脚本（`test-debug.sh` 跑
`lit-tests` + `koala-c-tests`，`test/lit.cfg` 转发 `KOALA_*`）不能单独证明
CMS 已被执行——当前 `KOALA_GC=cms` 仍回退 FULL，且脚本末尾 `echo "Done."`
未见 `set -e`，不能只凭退出码判定全过。验收矩阵：

| 构建 | FULL | CMS |
|---|---|---|
| Debug | 全量回归 | 并发专项及兼容用例 |
| Release | 全量回归 | 强制 VERIFY 专项 |
| ASAN | 全量回归 | 并发、回退及生命周期专项 |

CMS 测试还须证明：实际模式为 CMS 而非回退 FULL；实际进入过 `GC_CO_MARK`；
至少完成一个正常 CMS 周期；VERIFY 确实执行；并发专项至少 2 个 P 且存在
mutator 与并发标记重叠执行。性能/正确性报告不能只记录进程退出成功。

| 测试 | 验证目标 |
|---|---|
| 黑 List 插入白引用 + 删除旧路径（2.1 场景） | 插入屏障防漏标 |
| 先转移引用再删除 / 反序两种顺序 | 屏障时序 |
| List 扩容与标记交错 | 批量屏障 + 数组指针发布 |
| List 切片赋值 / extend | `gc_wb_copy` / `gc_wb_move` 覆盖 |
| 共享切片创建 / 别名写入 | 数组指针记录 + 别名元素屏障正确 |
| 共享切片后扩容 | 新旧数组可达性正确 |
| 非连续切片复制 | 逐元素记录完整 |
| 重叠切片赋值（memmove） | `gc_wb_move` 记录最终目标区间 |
| List 构造参数含引用 / native 批量构造 | 初始化屏障完整，不绕过 |
| Range extend 无扩容 | 新增整数元素零引用记录 |
| Range extend 触发扩容 | 区分元素（零）、复制与指针记录 |
| 同数组纯重排 / 腾位 | 不产生不必要的记录 |
| reverse 原地交换 | 零屏障记录 |
| sort 批量回写 | 记录目标区间正确，比较回调安全 |
| perm List 合法常量模板 / 非法普通引用 | 合法构造零记录；非法引用构造时拒绝 |
| CMS 开始前创建共享切片 | 旧数组可达性不依赖历史屏障 |
| 仅切片存活 | CMS 与 VERIFY 全数组扫描一致 |
| Dict 插入 / 更新与标记交错 | entry 屏障 |
| Dict rehash 与标记交错 | 原地紧凑双槽屏障（key/value 均保留）+ realloc 生命周期 |
| setdefault 命中 / 未命中 | 命中零记录；未命中正常插入记录 |
| 删除不触发缩容 | 零记录 |
| 删除触发缩容 | 搬迁记录完整 |
| rehash 无实际搬迁（`n == i`） | 零搬迁记录 |
| clear 后 Remark | 不访问旧 entries，允许保守过标记 |
| hash 回调期间触发 GC | 临时引用保持可达 |
| 相等比较回调修改字典 | 重新验证查找状态（version restart） |
| 合并期间源字典变化 | 不使用失效的 entry 地址 |
| 黑实例字段写白引用 + 删除旧路径 | 实例插入屏障防漏标 |
| 字段写入与标记交错（解释器 / JIT 各一组） | `OP_SET_FIELD` 两条路径屏障等价 |
| 同一份 JIT 机器码跨越屏障开关周期 | 记录数量随运行时状态变化 |
| JIT 写入接口包装引用 | 记录实际目标对象 |
| JIT 写入整数 / 浮点数 / nil | 零记录 |
| JIT 写入自身引用 | 正确记录，不破坏源值 |
| 连续覆盖同一字段 | 每次有效写入均记录 |
| 多字段构造期间触发 GC | 未初始化字段可安全扫描 |
| JIT 字段写入触发 WBBuffer 满 | 正确提交与更换 |
| JIT 寄存器缓存与字段写入交错 | 无过期值、无缓存污染（复用 test_jit_regcache） |
| FULL 模式字段写入基准 | 量化 helper 调用成本 |
| 并发期间新建实例并立即赋字段 | 构造初始化不免屏障 |
| 并发期间新对象立即丢弃 | 黑色分配、浮动垃圾 |
| 新黑 List 引用旧白对象 | 初始化不免屏障 |
| 对象最小初始化完成、构造未完成时触发 Remark | 可安全扫描：`_type` 与扫描字段合法，无未初始化访问 |
| 分配慢路径触发 gc_collect 跨越 CMS 周期 | 阶段重读：颜色与新黑登记归属正确周期 |
| 无 P 线程在 CMS 周期内尝试普通/大对象/perm/root 分配 | 全部 ASSERT 拦截（§3.4.1） |
| 无 P 线程在 CMS 周期内调用 gc_collect | 拒绝，不参与 nstopped 计数 |
| 2 P + 1 无 P 线程的 STW 边界 | nstopped 只计有 P mutator，STW 不提前完成 |
| Release 构建运行 CMS | VERIFY 强制启用，漏标检出与 Debug 一致 |
| 仅 VM 栈持有对象跨越整个周期 | 两次 STW 栈重扫 |
| List/Dict/Class 写入接口包装对象 | 正确记录目标对象（解释器/JIT 一致） |
| 接口包装整数 / 浮点数写入 | 零记录 |
| 批量复制混合 TValue | 仅记录有效引用 |
| 临时接口值跨越 GC | `kl_gc_protect_value` 保护正确 |
| 仅 ShadowStack 持有对象 | Remark 与 VERIFY 均发现 |
| 仅调度器持有活跃 G | G 自身不被回收 |
| Parked G 持有唯一引用 | 对象正常存活 |
| G 在两个 P 之间迁移 | 根枚举不遗漏 |
| 并发期间创建新 G | 新黑登记与栈扫描正确 |
| 并发期间 Task 完成 | 最新 result 不漏标 |
| 已完成 Task 仅被 List 持有 | Task 及 result 正常存活 |
| 已完成 Task 完全不可达 | VERIFY 不将其误判为根 |
| G 完成后 Region 被复用 | 不扫描历史栈地址 |
| Task 参数数组已释放 | 不访问历史 args |
| TaskGroup 持有任务引用 | 引用闭包完整 |
| 部分使用的 span（bump 边界） | 不访问 bump 之后的槽位 |
| 含 FREE 槽位的 span | VERIFY 与回退正确跳过 |
| 普通对象连续存活超过 255 轮 | 年龄饱和 254，仍正常扫描 |
| 并发期间小对象连续 refill | 无 span 遗漏 |
| 多 P 同时取得不同 sizeclass | 所有权正确 |
| freelist 槽位复用后黑色分配 | 初始颜色与登记正确 |
| full span 回退复位 | 全部已分配对象正确置白 |
| partial span 混合 FREE 与存活槽位 | 不访问 FREE |
| STW-2 flush 后用量超 max_size | 升级完整回退 |
| 大量短命新黑对象造成内存压力 | 回退后释放不可达对象 |
| 完整回退后连续触发下一轮 | 无历史颜色污染 |
| 正常与回退路径统计对照 | 无重复结算 |
| Sweep 后空 span 释放 | 使用新 trigger 计算保留量 |
| 连续多个 CMS 周期 | 无 span 丢失、无计数漂移 |
| 4 P + `KOALA_GC_MAX=1` 启动分配 | 明确 OOM，不挂起（§3.1 启动策略 A） |
| 1 P + 极小堆上限 | 明确 OOM，不无限重试 |
| worker 启动前批量创建 G（test_proc 场景） | 不发生 STW 死锁 |
| 正常程序退出 / fast-exit | 拆除运行时资源前 GC 已静止（§3.1 退出静止条件） |
| CO_MARK / STW-2 期间 quit 请求（GC 线程测试钩子） | 完整收尾并发布结果后退出，不提前销毁资源 |
| worker 重平衡后申请 GC | 禁止新请求 |
| 运行期 import 新模块跨越 GC 周期 | root 发布窗口安全、半加载模块可扫描 |
| FULL 模式 VERIFY 分流基准 | 标记吞吐无明显回退 |
| `KOALA_GC_VERIFY=0` + cms | VERIFY 仍强制执行 |
| 多 P 高频写 List | WBBuffer 交接无丢记录 |
| 同一 P 上多个 G 交替写入 | 共享同一 WBBuffer，记录归属 P 而非 G |
| G 从 P0 迁移到 P1 后继续写入 | 后续记录进入 P1，P0 已有记录不丢 |
| G 频繁 yield / park | 正确性不依赖 flush |
| STW 收取所有 P 的未满 buffer（含迁移后的原 P） | 无遗漏、无重复消费 |
| STW 请求期间最后一次写入才触发 force_full | STW-2 停稳后最终检查、正确回退 |
| 多 P 同时黑色分配 | P-local NewBlackBuffer 记录完整、收取无遗漏 |
| buffer 满 / 空闲池耗尽 | 先取新 buffer 再提交旧 buffer，无丢记录、无重复消费 |
| 池耗尽 + malloc 失败且 GC 正在消费 filled 队列 | buffer 所有权唯一：旧 buffer 保留在 P，无双消费、无悬空引用 |
| 单 P 新黑分配超过一个分块容量 | NewBlackBuffer 分块扩展正常；分块分配失败走 `force_full` 回退 |
| buffer 池耗尽 + malloc 失败 + STW 请求同时发生 | `force_full` 完整回退，无循环等待、无死锁 |
| 信号慢路径调用公共 `kl_enter_safepoint` | 不执行 flush、不加普通锁、不 malloc |
| 系统调用期间跨越 STW-1 | 返回后正确观察并发阶段 |
| idle P 跨越 STW-1 后恢复 | 首次写入正确执行屏障 |
| ticket 等待者跨越多个周期 | 恢复后观察实际阶段 |
| STW-1 恢复后的首次分配 | 黑色分配且正确登记 |
| STW-2 恢复后的首次分配 | 白色分配 |
| 多 P 同时置位 force_full | 不丢失回退请求 |
| force_full 置位后继续写入 | 不发生错误清零 |
| 新周期与上一轮压力请求交错 | 不误清新请求 |
| filled 队列提交与 STW 交错 | 无锁循环等待 |
| GC 消费 buffer 时触发扫描回调 | 不持有队列锁 |
| FULL 模式阶段判断基准 | 量化原子读取开销 |
| 普通 String 仅由对象图持有 | 底层 data 完整存活 |
| 普通 Bytes 仅由对象图持有 | 底层 data 完整存活 |
| String / Bytes 切片共享存储 | 共享底层块不被提前回收 |
| List VALUES 并发写入 | 并发阶段不读取元素 |
| Tuple VALUES | 同样延迟到 Remark |
| VALUES 由 WBBuffer 直接发现 | 不绕过延迟扫描 |
| 未知 native 类型 | 默认延迟 |
| HashSet 与迭代器 | Remark 完整扫描 |
| Path / File / Process | 不在并发阶段执行 `_mark` |
| TValue 保护后替换引用 | 更新后的引用安全存活 |
| 独立 VALUES 指针跨越 GC | ShadowStack 正确保护 |
| 并发扫描回调执行检查 | 不调用用户代码、不分配 GC 对象 |
| CO_MARK 切换 REMARK | 屏障自动失效，既有记录完整消费 |
| 灰队持续非空时设置 force_full | 无需正常排空即可请求 STW-2 |
| 延迟灰对象持续非空（v1 白名单为空） | 不阻塞 CO_MARK 正常终止，Remark 统一排空 |
| filled 队列持续非空时设置 force_full | 不因等待排空延迟回退 |
| WBBuffer 满且 malloc 失败后连续写入 | 不越界、不覆盖、不等待 |
| force_full 后继续黑色分配 | 不依赖新增登记，完整回退正确 |
| 回退等待窗口内连续复合结构写入 | 结构提交完整，停稳后可安全扫描 |
| CMS 完整回退重新标记 | VERIFY 检查重新标记结果 |
| CMS 回退时 VERIFY 资源耗尽 | panic，不递归回退 |
| 默认 FULL 回收 | 不进入 VERIFY、不使用 CMS 临时队列 |
| 新黑含引用对象仅由新黑父对象持有 | `new_black_queue` 补扫，子引用不漏标 |
| 屏障关闭 / 非引用值写入 | WBBuffer 零记录 |
| 单槽、批量、Class 双路径、Dict 双槽的记录级检查 | 屏障目标、数量、过滤与提交正确，不依赖最终存活 |
| 连续多轮 CMS + 显式 gc.collect 混合 | 状态重置、ticket 合并 |
| 并发标记中途内存压力回退 STW | 队列清空、颜色复位、可达对象完整存活 |
| 多 P 同一并发周期内调用 gc.collect | ticket 合并（STW-2 截止快照）、无死锁、无遗漏唤醒 |
| BYTES 对象参与标记 | 直接白→黑，不进灰队 |
| 大对象置灰后触发 STW 回退 | `large_list` 颜色复位、子引用重新标记 |
| 多 P 存在未满 WBBuffer 时触发回退 | buffer 与提交队列清空、无残留记录 |
| Sweep 结束与恢复世界之间的 ticket 边界 | 截止快照正确、恢复世界后的新请求归下一轮 |
| 大对象分配触发内存压力 | 升级完整 STW 回退，原因计数正确 |
| 新黑对象大量失去引用后内存压力 | 完整回退重新判定可达性、释放空间 |
| 并发期间重新取得 span 后回退 | MCache 全部归还，Sweep 前 `mc.cur[]` 全空 |
| 回退后连续启动 CMS | 无残留颜色、队列及回退标志 |
| 单 P 发起 CMS | 正常完成不死锁（无并发 mutator 为预期行为） |
| 全部 P 同时等待 ticket | GC 线程独立完成周期 |
| 第 1 轮等待者延迟至第 2 轮开始 | 返回第 1 轮释放量（每 P 结果槽，不读共享 last） |
| 连续三轮 GC，首轮等待者延迟 | 结果不被覆盖 |
| 多 P 合并同一 ticket 周期 | 所有请求者返回相同释放量 |
| 内存压力触发完整回退 | 返回实际回退 Sweep 释放量，非被放弃的并发统计 |
| 回退后仍超过 max_size | 按既有 OOM 策略处理，不无限重试 |
| VERIFY 发现多标（黑但不可达） | 允许正常 Sweep，仅计数浮动垃圾 |
| 黑色父对象引用白色子对象（VERIFY 专项） | VERIFY 检出漏标，Sweep 前 panic |
| VERIFY 前后颜色快照对比 | 所有对象颜色完全不变 |
| 循环引用、自引用、深层对象链 | 独立去重正确，迭代遍历不依赖调用栈 |
| 不可达黑色大对象 | 全堆对照多标计数正确 |
| 人工残留灰色对象 | 禁止进入 Sweep |
| VERIFY 内存分配失败 | panic，不跳过校验后 Sweep |
| VERIFY 前后 CMS 队列对比 | gray_dq / new_black_queue 不受污染 |

C 级测试放 `test/test-c/`（参照 `test_gc.c`、`test_gc_span.c`），
koala 级放 `test/test-run/`（参照 `test_gc_trigger.kl`）。
运行沿用现有脚本：`./build-debug.sh`、`./test-debug.sh`、
`./test-asan.sh`（对漏标 use-after-free 最敏感）、`./test-release.sh`。

## 6. 分阶段实施计划

每阶段结束保持现有 GC 全量回归可通过；默认 STW 模式行为不变。
实施原则：**验证设施先于并发功能**；步骤 10 之前不真正开启并发回收；
每步独立编译、测试、验收；三色语义与 STW 机制全程不改。

**实施前置阻塞项**（须在对应步骤前闭合，不散落于正文）：

| 前置事项 | 最迟完成时间 | 当前状态 |
|---|---|---|
| 启动窗口死锁独立复现确认 | 步骤 1 前 | 未复现 |
| CMS 测试入口设计（§5.1.5） | 步骤 1 | 待明确 |
| 原子阶段发布接口 | 步骤 1 | 已实现（`gc_switch` release 写 + `gc_phase_valid` 校验，`gc_phase` acquire 读） |
| Dict 回调临时指针问题确认 | 步骤 7 前 | 未复现 |
| String/Bytes 安全发布审计 | 加入并发白名单前 | 未完成，可保持空白名单 |
| 三条恢复同步证明 | 步骤 10B 前 | 已闭合（见 koala_gc_cms_10a_hb.md） |
| 启动与退出静止协议 | 步骤 10B 前 | 已实现（10A.1） |
| 完整模拟周期与回退验收 | 步骤 10B 前 | 已通过（test_gc_cycle） |

启动死锁与 Dict 回调问题继续独立处理，不混入 CMS 状态机改造。

| 步骤 | 内容 | 验收 |
|---|---|---|
| 0 ✅ | `GC_FULL` 状态 + `KOALA_GC` 环境变量（默认 full，cms 提示回退） | 已完成：冒烟 + 全量回归 |
| 1 | CMS 状态机扩展（MARK_ROOTS / CO_MARK / REMARK / SWEEP）+ `gc.state` 原子化与统一阶段读取/切换接口 + 合法阶段转换 + 阶段名称表 + CMS 测试入口（§5.1.5），**仍全程 STW** | FULL 序列 DONE→FULL→DONE 不变；CMS 模拟序列 DONE→MARK_ROOTS→CO_MARK→REMARK→SWEEP→DONE 且 mutator 始终停止；非法转换可识别；编译 + 全量回归 |
| 2 | `gc_wb_*` API 接入写入路径（屏障默认关闭，空实现）+ 统一引用提取语义（§2.2，含接口包装）+ 屏障开关由 `gc.state` 派生（无独立 `wb_enabled`） | 写入行为与原实现一致；引用识别单元测试（接口包装引用/非引用）；全量回归 |
| 3 | P-local WBBuffer：预分配、提交队列、空闲池、STW 收取、`force_full` **失败置位与禁止错误清零**（完整回退协议见步骤 8–9；G 让出/迁移不依赖 flush，普通上下文 flush 为可选优化）+ 队列锁禁止嵌套（§2.3） | 无丢记录、无重复消费；G 迁移/多 P 归属正确；资源耗尽置位正确、与 STW 并发无死锁；持队列锁无 gc_collect/分配器锁/malloc/回调（C 级测试） |
| 4 | 独立 STW 验证标记（§5.1：VERIFY 遍历模式、独立 visited/工作队列/来源链、全堆对照，CMS 模式全构建强制）+ 阶段测试钩子（仅测试构建）+ VERIFY 独立输入构造（§5.1.6） | 能检出人为构造的漏标（白可达/灰残留/FREE 引用/VALUES 与大对象子引用漏标）；VERIFY 零颜色改动、零队列污染；bump/FREE 槽位边界与 Sweep 一致；灰色残留与资源耗尽均禁止 Sweep；循环引用正确终止 |
| 5 | Class 实例字段写屏障（4.4 清单：解释器 `OP_SET_FIELD` + JIT helper `kl_jit_set_field`，运行时开关、标准布局限定） | 回归 + L1/L2 记录级屏障测试（含真实 JIT 执行、跨越开关周期；完整集成见步骤 8–10）；FULL 模式基准量化 helper 成本 |
| 6 | List 写屏障（4.2 六类清单：单槽 / 批量与重叠移动 / 扩容发布 / 切片共享别名 / 构造与 native 初始化 / 豁免边界） | 回归 + L1/L2 记录级屏障测试（含共享切片、重叠移动、perm 模板约束；完整集成见步骤 8–10） |
| 7 | Dict 写屏障（4.3 清单：统一入口插入 / 覆盖 / setdefault / 删除缩容 / rehash 紧凑 / clear + 回调与重入边界） | 回归 + key/value 双槽 L1/L2 记录测试 + 结构一致性与回调安全测试（完整集成见步骤 8–10） |
| 8 | Initial Mark / Remark 拆分、复用 `gray_dq` 延迟扫描（**不新增队列**，§3.5 规则 6）、栈两次全扫、G/Task 扫描模型（§3.3）、GC 块分类与 VALUES 统一延迟（§3.5/§4.5 约束 1）、`force_full` 灰队安全放弃（仍 STW 模拟） | L3 标记闭包正确；VALUES 全部延迟、未知类型默认延迟；延迟灰对象不阻塞 CO_MARK 终止；Task 生命周期测试（模拟完成 / Region 复用 / args 释放）；全量回归 |
| 9 | 黑色分配与 P-local NewBlackBuffer（分块链表）补扫、分配-初始化-发布协议（§3.4.1：阶段重读、无 P 限制、分配重试、span 所有权转移）、ticket 合并（STW-2 截止快照 + `force_full` 最终检查 + 压力判定先于 ticket + **每 P 同步请求结果槽**）、颜色复位、`force_full`/内存压力 STW 回退（含 MCache 重收取与统一收尾，分配器收尾仅一次）（L4 完整模拟周期，仍 STW） | 新黑子引用完整存活；构造期间无不安全扫描；资源耗尽、分配与内存压力测试无死锁；两条路径 Sweep 前 `mc.cur[]` 全空；模拟新建 G 登记与补扫正确；多周期无 span 丢失与计数漂移；模拟延迟等待者返回所属周期释放量、结果不被下一轮覆盖（真实并发交错见步骤 10） |
| 10 | **开启真正的并发标记**（`KOALA_GC=cms`），内部分三小阶段：**10A 并发开启前安全审计**（启动策略 A、退出静止、三条恢复同步证明、阶段发布顺序、队列锁禁嵌套、白名单与 `_mark` 契约、ShadowStack 审计、步骤 9 模拟周期通过，仍不开并发）；**10B 开启真实并发**（STW-1 恢复 mutator、GC 并发标记、STW-2 停稳与最终检查、Remark/VERIFY/Sweep、完整回退）；**10C 并发验收**（多 P 真实交错、压力与故障注入、请求结果槽跨周期、调度器生命周期、Debug/Release/ASAN 回归）+ 强制 VERIFY（§5.1，无关闭开关）+ 内存序契约/`force_full` 单调性（§3.1） | **漏标为零、零残留灰色**（多标允许，§4.5）；屏障记录级测试、VERIFY + ASAN 全过；极小堆上限启动明确 OOM 不挂起、退出拆除前 GC 已静止；三条恢复路径阶段观察测试通过；白名单/回调契约、TValue 保护替换与 VALUES 指针保护测试通过；并发专项 ≥2 P 且证明 mutator 与并发标记重叠 |
| 11 | 多 P 压力测试、停顿与吞吐评估（含修改前/后 FULL 与 CMS 三组基线、VERIFY 独立耗时、停顿分位数）；如环境支持可选 TSan 专项（非强制构建依赖） | 实验报告（指标见下表） |

实验顺序为 **Class → List → Dict**：先验证固定内联字段的单槽屏障（最简单），
再验证动态数组的批量写入，最后验证哈希表的 rehash 原地紧凑（最复杂）。

**实施顺序调整（2026-12）**：步骤 8 先行，步骤 6/7 推后——步骤 8 全程
STW 模拟，不依赖 List/Dict 屏障（步骤 5 的 Class 屏障与人工构造的屏障
记录已足以支撑 L3 标记闭包测试）；步骤 6/7 完成后其 L1/L2 记录级测试
再并入完整集成验收。

**10B 实验范围（2026-12）**：真实并发 CMS 只用自定义 Class 对象图验证
（叶子可用 str、bytes）；List/Dict 屏障（步骤 6/7）继续延后，不纳入 10B。
并发扫描白名单保持为空，所有 `_mark` 回调只在 Remark（STW）执行；
VERIFY 在每个 CMS 周期强制执行，无关闭开关。`KOALA_GC=cms` 为受限实验
模式，默认仍为 FULL。

**10B 状态（2026-12-15）：已完成。** `gc_cms_collect` 接入 GC 线程；
`test_gc_cycle` 覆盖 2 P 真实重叠、缓冲区回退、压力请求合并回退、
ticket 等待者跨 CMS 周期恢复；`test_gc_cms_class.kl` 共 5 条 RUN 配置
（THREADS=2 / 4 / 4+JIT=0 / 4+JIT_THRESHOLD=1 / 2+GC_MAX=64M），5 种
配置各重复 20 次无 VERIFY panic，结果精确匹配（链长 31、和 124434、
str 与 bytes 内容逐字节校验、末链经 `gc.collect()`）。评审修复：R1 新增 `cms_concurrent_consume`，GC
线程在 mutator 仍运行时消费真实写满的 WBBuffer 并染灰目标（测试钩子
`GC_TEST_CONSUMED_HOOK`）；R2 `cms_buffer_fallback` 改用 `gcwb.c` 的
`GC_WB_TEST_FAIL` 分配失败注入（仅 test_gc_cycle 目标编译），走真实
缓冲区耗尽路径置位 `force_full`。延至 10C：未消费结果槽跨周期测试、CMS 周期内
线程退出、原 14 类交错场景清单核对、10A 遗留 P2（退出竞态检查时机）。
**10C 验收矩阵（2026-12-15 定稿，共 30 项）**：原计划 14 类交错场景清单
未入库，HB-02、05、08、09、13、14 的原始定义无法恢复，不再沿用原编号，
也不声称覆盖；10C 按下表验收。“现有覆盖”区分真实并发与模拟（步骤 9
STW 模拟），模拟覆盖不能替代真实并发验收。

| 编号 | 类别 | 场景 | 验收标准 | 现有覆盖 | 状态 |
|---|---|---|---|---|---|
| A1 | 多 P 交错 | 2 P 真实重叠 | mutator 与并发标记重叠，VERIFY 通过 | `cms_real_overlap` | ✅ |
| A2 | 多 P 交错 | GC 并发消费写满的 WBBuffer | mutator 运行中目标被染灰，无重复消费 | `cms_concurrent_consume` | ✅ |
| A3 | 多 P 交错 | 多 P 改写 Class 对象图 | 结果精确、`cms_cycles > 0` | `test_gc_cms_class.kl` | ✅ |
| A4 | 多 P 交错 | 真实 CMS 周期内多 P 同时恢复 | 无越门、恢复后阶段观察正确 | `cms_multi_resume`（3 P 经真实 STW-1 门控同时恢复至 `GC_CO_MARK`） | ✅ |
| B1 | 故障注入 | WB 缓冲耗尽 | 置位 `force_full`、完整回退 | `cms_buffer_fallback` | ✅ |
| B2 | 故障注入 | NB 分块分配失败 | 置位 `force_full`、完整回退 | `cms_nb_fallback`（`GC_NB_TEST_FAIL`） | ✅ |
| B3 | 故障注入 | 并发期间压力请求 | 并入当前周期、原因计数正确 | `cms_pressure_fallback` | ✅ |
| B4 | 压力 | CMS 下极小堆上限 | 明确 OOM，不挂起、不无限重试 | 启动期：`test_gc_tiny_heap_oom.kl`（CMS RUN）；运行期：`die_cms_tiny_heap_oom`（先完成一次真实 CMS 周期，再收紧上限触发 OOM，父进程匹配 `gc: out of memory`） | ✅ |
| B5 | 临界窗口 | STW-2 请求期间最后一次写入触发 `force_full` | 停稳后最终检查并回退 | `cms_stw2_last_write`（`GC_TEST_STW2_HOOK`） | ✅ |
| B6 | 临界窗口 | 多 P 同时置位 `force_full` | 不丢请求、只回退一次 | `cms_multi_force_full`（3 P，失败分支钩子对齐两次真实置位） | ✅ |
| B7 | 临界窗口 | `force_full` 后继续写入与黑色分配 | 不越界、不覆盖、不等待，完整回退 | `cms_multi_force_full`（WB 与 NB 两条路径；永久根 → 新黑 h → x → y 回退后全部存活；已满 WB 不追加、未满 WB 继续追加） | ✅ |
| B8 | 临界窗口 | GC 消费 filled 队列时 WB 分配失败 | 所有权唯一，无双消费、无悬空引用 | `cms_consume_exhaust`（永久根 + 9 目标 + `on_free` 跟踪，含回退重新判定可达性） | ✅ |
| C1 | 结果槽 | ticket 等待者跨 CMS 周期恢复 | 返回本轮结果、恢复后阶段正确 | `cms_ticket_across_cycle` | ✅ |
| C2 | 结果槽 | 第 1 轮结果未消费，第 2 轮完成 | 仍返回第 1 轮释放量 | `cms_unconsumed_two_cycles`（`GC_TEST_PRECONSUME_HOOK`，暂停期间释放 `gc.lock`） | ✅ |
| C3 | 结果槽 | 第 1 轮结果未消费，连续三轮 | 结果不被覆盖 | `cms_unconsumed_three_cycles`（3 P，两个历史槽并存，逆序消费） | ✅ |
| C4 | 结果槽 | 多 P 同周期请求 | 返回相同释放量 | `cms_multi_request_same_batch`（CO_MARK 内真实 `gc_collect`，单周期） | ✅ |
| C5 | 结果槽 | STW-2 截止快照边界 | 截止后新请求归下一轮 | `cms_ticket_cutoff_boundary`（`GC_TEST_PUBLISH_HOOK`：恢复世界后、发布前注册） | ✅ |
| C6 | 结果槽 | 全部 P 同时等待 ticket | GC 线程独立完成，无死锁 | `cms_all_waiting_{2,4,8}` | ✅ |
| D1 | 生命周期 | CMS 周期内线程退出 | 停止计数平衡、周期正常完成 | `cms_worker_exit_{comark,stw2}`、`cms_multi_worker_exit_{4,8}`、`cms_exited_worker_across_cycles`；真实调度器 `test_threads_cms`（test_proc） | ✅ |
| D2 | 生命周期 | 退出竞态检查时机（10A 遗留 P2） | CMS 下请求过快检查后被锁内复查拒绝 | `die_cms_request_races_quiesce`、`cms_quiesce_after_cycles`、`die_cms_{collect,ready}_after_quiesce` | ✅ |
| D3 | 生命周期 | main 返回后存活协程触发 CMS | `cms_cycles > 0`，正常退出与快速退出均通过 | `test_gc_cms_outlive_main.kl`（1/2/4/8 线程 × 正常/快速退出、JIT 组合，每轮检查周期增长与对象链） | ✅ |
| E1 | 回归 | Debug 全量 | 0 失败 | `./test-debug.sh`（10C.6 最终版本）：lit 697/697，CTest 25/25 | ✅ |
| E2 | 回归 | Release 全量 | 0 失败 | `./test-release.sh`：lit 697/697，CTest 25/25 | ✅ |
| E3 | 回归 | ASAN 全量 | 0 错误、0 泄漏 | `./test-asan.sh`（`ASAN_OPTIONS=detect_leaks=1`）：lit 697/697，CTest 24/24（`c_wsdeque_tsan` 因 TSan 不能与 ASan 共用，按 CMake 设计不编入），无 ASan / LSan 报告 | ✅ |
| E4 | 稳定性 | 多 P 长时间压力 | 见下方门槛 | `test/stress/gc_cms_stress.sh 100 10000`（Debug，加载 `build/debug/lib/libkoala.so`）。10C.6 最终复验：1200 次全部通过，单 P 13,200 周期（仅退化路径），多 P 38,164 周期。首轮复验曾在 2 P、`KOALA_JIT=0` 第 11 次触发 `gc_mark` 断言，根因为 VM 新建帧残留旧引用（非 CMS 算法），普通调用路径已修复，尾调用与 JIT 直接调用路径仍待修，见 issue 164 | ✅ |
| F1 | 回退完整性 | 回退后缓冲区清理 | WB、NB、filled 队列无残留 | 真实回退路径：`GC_TEST_FALLBACK_HOOK(1)`（全量重标记后、Sweep 前）+ `gt_batch_state_clean`，覆盖 WB / 压力 / NB 三种回退 | ✅ |
| F2 | 回退完整性 | 回退后颜色复位 | 无残留灰色，存活对象颜色正确 | 永久根 → A → B（新黑）→ C（新黑大对象）存活且为白、引用不变；D（新黑）、E（老）经 `on_free` 确认释放；`gray_dq` 为空 | ✅ |
| F3 | 回退完整性 | 回退时 MCache 收取 | Sweep 前所有 `mc.cur[]` 为空 | `GC_TEST_FALLBACK_HOOK(0)`（判定回退后、VERIFY 前）检查全部为空，并断言并发期间曾非空 | ✅ |
| F4 | 回退完整性 | 回退与正常 CMS 交替 | 无状态污染、计数不漂移 | `cms_fallback_alternate`：正常 / WB / 正常 / 压力 / 正常 / NB × 3 轮，逐轮断言计数增量与状态干净 | ✅ |
| F5 | 回退完整性 | 压力请求跨周期交错 | 不误清下一轮请求 | `cms_fallback_pressure_interleave`：N 为 WB 回退，发布前注册压力请求；N 不消费该请求，N+1 压力回退返回准确释放量，N+2 正常 | ✅ |

**E4 门槛**：P 数 1、2、4、8；JIT 默认、`KOALA_JIT=0`、
`KOALA_JIT_THRESHOLD=1`；每种配置至少 100 次；累计实际 VERIFY 的 CMS
周期不少于 10,000；超时、崩溃、VERIFY 失败、ASAN 错误均为 0。单 P 只验收
退化路径，不计入真实并发证明。

**10C 约束**：C2、C3 的测试钩子不得持有 `gc.lock` 阻塞（否则人为阻止
下一周期启动）；所有故障注入钩子仅编入测试目标；保持 Class-only 范围，
不扩大并发扫描白名单，VERIFY 全构建强制。

**10C 实施顺序**：10C.1 矩阵定稿（本节）→ 10C.2 A4、B1–B8 → 10C.3
C1–C6 → 10C.4 D1–D3 → 10C.5 F1–F5、E4 → 10C.6 E1–E3。



**各步骤独立交付目标**（保留 0–11 编号，10 内分 A/B/C）：

| 步骤 | 独立交付物 | 是否真正并发 |
|---|---|---|
| 0 ✅ | FULL 基线 | 否 |
| 1 | 可验证的状态机与原子阶段 | 否 |
| 2 | 统一屏障 API | 否 |
| 3 | 可独立测试的 WBBuffer | 否 |
| 4 | 可独立发现漏标的 VERIFY | 否 |
| 5 | Class 记录级正确性 | 否 |
| 6 | List 记录级正确性 | 否 |
| 7 | Dict 记录级正确性 | 否 |
| 8 | 延迟扫描与标记闭包 | 否 |
| 9 | 完整 CMS 模拟周期及回退 | 否 |
| 10A | 并发安全前置条件 | 否 |
| 10B | 真正并发 CMS | 是 |
| 10C | 并发正确性验收 | 是 |
| 11 | 性能实验报告 | 是 |

**实验指标（步骤 11 报告必须包含）**：

| 指标 | 用途 |
|---|---|
| 修改前 FULL 吞吐 | 原始基线 |
| 修改后 FULL 吞吐 | 关闭屏障时的兼容成本 |
| CMS 吞吐 | 实验整体成本 |
| Concurrent Mark 扫描对象数 | 衡量实际并发工作量 |
| Remark 扫描对象数 | 衡量延迟扫描成本 |
| WBBuffer 记录数、提交次数 | 衡量屏障成本 |
| VERIFY 漏标数、多标数、残留灰色数 | 验证正确性 |
| VERIFY 独立耗时 | 区分验证成本与标记成本（v1 强制 VERIFY） |
| STW-1 总停顿 / STW-2 总停顿 | 根扫描准备 / Remark+VERIFY+Sweep 成本 |
| 停顿 P50/P95/P99/最大值 | 避免平均值掩盖尾部停顿 |
| 并发阶段 mutator 分配量 | 确认真实并发工作负载 |
| NewBlackBuffer 峰值 | 新黑补扫内存成本 |
| STW 回退次数（按原因分类） | 区分内存压力与资源耗尽 |

v1 首要目标是**验证正确性**：所有可变对象延迟到 Remark 扫描是安全取舍，
并发阶段实际承担的标记工作有限，**不应预设一定能够降低停顿**。

步骤 10 完成即得到可评估的中间版本：

```text
STW Initial Mark → Concurrent Mark → STW Remark + Sweep
```

先用它验证并发标记正确性，再决定是否投入并发清除与全对象屏障改造。

## 7. 设计冻结条件与实施门槛

**冻结判定**（✅ 表示设计层面已明确，不代表代码已实现或运行验证通过）：

| 冻结条件 | 状态 | 说明 |
|---|---|---|
| 实验范围固定 | ✅ | List / Dict / 用户 Class |
| 默认 FULL 兼容 | ✅ | 不改变默认回收算法 |
| 三色与 GCHeader 布局固定 | ✅ | 不新增颜色，不改变对象头布局 |
| 写屏障接口与覆盖范围 | ✅ | 单槽、批量、移动、底层指针 |
| WBBuffer 所有权 | ✅ | P-local 与队列交接明确 |
| 资源耗尽后的继续写入 | ✅ | §2.3 回退等待窗口 |
| 并发标记终止条件 | ✅ | 正常排空 / force_full 提前结束 |
| 对象初始化与发布 | ✅ | 六条协议明确 |
| 并发扫描白名单 | ✅ | 默认封闭，允许空白名单 |
| G / Task 根模型 | ✅ | 生命周期与扫描边界明确 |
| 完整回退与颜色复位 | ✅ | arena 与 large object 均覆盖 |
| 回退路径 VERIFY | ✅ | CMS 回退后仍强制 VERIFY |
| 请求合并与结果槽 | ✅ | 每 P 独立结果槽 |
| 启动与退出设计 | ✅ | 策略已定义，运行时验证待实施 |
| 恢复同步证明 | 🔒 | 隔离至步骤 10A |
| 分阶段独立验收 | ✅ | L1–L5 与 10A/B/C 边界统一 |
| Mermaid 视觉渲染 | ⏳ | 冻结前须实际确认五张图 |
| 性能评估指标 | ✅ | 三组基线与停顿分位数 |
| 无多余新机制 | ✅ | 保持最小实验范围 |

**实施门槛**（冻结后只保留明确门槛，不再继续常规设计轮次）：

| 阻塞项 | 最迟处理时间 | 处理原则 |
|---|---|---|
| Mermaid 实际渲染确认 | 文档冻结前 | 检查五张图 |
| 启动死锁独立复现 | 步骤 1 前 | 不混入 CMS 改造 |
| CMS 测试构建入口 | 步骤 1 | 保持生产入口不变 |
| Dict 回调临时指针确认 | 步骤 7 前 | 独立复现与处理 |
| String/Bytes 安全发布审计 | 加入白名单前 | 未通过则保持空白名单 |
| 三条恢复同步证明 | 步骤 10A | 未闭合不得进入 10B |
| 启动退出协议落地 | 步骤 10A | 先于真实并发 |
| 完整模拟周期及回退 | 步骤 10A | 必须通过 |

启动死锁与 Dict 回调问题仍属源码审计发现的潜在问题，未运行复现，独立处理。
完成本轮修订、结构校验及 Mermaid 实际渲染确认后，正式冻结 CMS v1 设计，
结束常规设计评审，转入实施前置问题确认；不再增加新的 GC 状态、屏障种类、
对象头字段、公开配置项或并发扫描对象。

## 8. 已知重大设计缺陷（10C 统一 Review，2026-12-16）

10C 统一 Review 发现以下三项设计层面的缺陷。它们不影响回收正确性（E1–E4 全部通过），但直接限制 v1 能声称的能力，**定级为重大设计缺陷**，进入 Step 11 前必须给出处理方案。

| 编号 | 缺陷 | 影响 |
|---|---|---|
| D-1 | 并发阶段几乎不做标记工作 | v1 不能声称缩短停顿 |
| D-2 | 每个 CMS 周期强制 VERIFY | STW-2 停顿与 CPU 开销显著增加，未测量 |
| D-3 | CO_MARK 期间 `gc.collect()` 并入当前周期 | 请求方得到的是请求前已开始那一轮的结果 |

### 8.1 D-1：并发阶段几乎不做标记工作

**正确的 CMS 分工**：CO_MARK 必须并发完成**全部**标记工作，即从初始标记的灰对象出发追完整个可达闭包；Remark 只处理 CO_MARK 期间写屏障与新黑分配产生的**少量增量**。停顿时间由增量大小决定，与堆大小无关。

**v1 的设计偏离了这一分工**：这不是实现遗漏，而是设计本身的规定。§3.3 两次 STW 职责表写明可变对象"保持灰色留在 `gray_dq`，不并发展开"，由 Remark"统一展开并追完可达闭包"；§4.5 约束 1 与 §3.5 规则 4、6 规定非白名单对象一律延迟到 Remark，而 v1 白名单为空。结果是 Remark 承担了全部标记，CO_MARK 退化为只搬运屏障记录。

**现状**：`gc_co_mark()` 只消费已写满的 WBBuffer，把记录的目标从白染灰放入 `gray_dq`，**不展开任何灰色对象**。初始标记得到的灰对象、屏障记录产生的灰对象、P-local 未满的屏障记录、新黑对象补扫，全部留到 STW-2 的 `gc_remark()` 在停顿内完成，Remark 还会强制重扫全部根与栈。

**设计成因**：未接屏障的类型（Module、Set、Task 等）无法安全并发展开；`TValue` 为 16 字节非原子，并发读可能撕裂；List / Dict 扩容会替换并释放旧存储。v1 用"全部延迟到 Remark"规避这些问题，换来正确性，却放弃了 CMS 的核心收益。

**后果**：

- 标记的主要工作量仍在 STW 内，STW-2 停顿与 FULL 模式同量级，并额外承担屏障记录与新黑对象的处理。
- CMS 相对 FULL 的唯一收益来源（把标记移出停顿）在 v1 中不存在；写屏障与 NewBlackBuffer 的成本却已全部付出。
- E4 只证明正确性，不证明停顿改善；任何"CMS 降低停顿"的表述都不成立。

**处理方向**：CO_MARK 必须能并发展开全部类型，这需要先补齐前置条件：

1. 所有含引用的类型接入写屏障，而不只是 List / Dict / Class。
2. 解决 `TValue` 并发读撕裂（原子发布或版本校验）。
3. 可变容器的存储指针原子发布，旧存储延迟到周期结束后释放。

完成后 Remark 只收取屏障增量、补扫新黑对象、重扫根与栈。Step 11 先测量 FULL 与 CMS 的 STW-2 停顿，作为改造前的基线。

### 8.2 D-2：每个 CMS 周期强制 VERIFY

**现状**：`gc_cms_collect()` 在 STW-2 内对正常路径与回退路径都无条件调用 `gc_verify_run(NULL)`，独立于 MARK 对全堆再做一次可达性遍历和对照（§5.1），不受构建类型与条件编译控制。

**后果**：

- 每个周期在停顿内多做一次完整标记，STW-2 停顿至少翻倍，与 D-1 叠加后 CMS 停顿可能长于 FULL。
- VERIFY 需要独立 visited 表与工作队列，带来额外内存与分配，内存不足时会 panic。
- 当前没有任何停顿或吞吐数据，开销完全未知。

**处理方向**：Step 11 测量 VERIFY 占 STW-2 的比例；再决定生产构建是否保留强制 VERIFY、改为抽样，或仅在测试构建启用。修改前需保持"VERIFY 全构建强制"的 10C 约束不变，变更须单独评审。

### 8.3 D-3：CO_MARK 期间 `gc.collect()` 并入当前周期

**现状**：`gc_register_request()` 在 CO_MARK 期间登记的 ticket 不会启动新周期；STW-2 的 `gc_close_batch()` 截止快照把它归入当前批次，`gc_finish_batch()` 给它填入本轮释放量（C4、C5 覆盖此行为）。

**后果**：

- 当前这一轮在请求之前已完成初始标记。请求时刻已变为垃圾、但在初始标记时可达的对象，本轮不会回收。
- 调用方看到 `gc.collect()` 返回，却不能保证"调用前已不可达的对象已被回收"；依赖这一语义的程序（测试、资源释放、内存统计）会得到偏小或不稳定的结果。
- 与 FULL 模式的语义不一致：FULL 下 `gc.collect()` 总是在请求之后完整标记一次。

**处理方向**：明确 `gc.collect()` 的语义承诺。若要求"请求后完整一轮"，CO_MARK 期间的显式请求应归入下一批次（截止快照只接收周期开始前的请求），或在当前周期结束后再追加一轮。压力请求保持现有回退逻辑。修改涉及 ticket 截止规则，须同步更新 C4、C5 的预期并重新验收。

### 8.4 对 10C 结论的约束

- 10C 只能按"Class-only 范围内 CMS v1 正确性验收通过"关闭，不得声称停顿或吞吐改善。
- D-1、D-2 需要 Step 11 的测量数据才能决策；D-3 需要先确定 `gc.collect()` 的语义。
- VM 栈帧残留旧引用（issue 164：尾调用、JIT 直接调用、`_incr_stack_top`）是独立的 VM 缺陷，不在本节范围内，FULL 与 CMS 均受影响。

