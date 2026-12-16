# Koala CMS GC 步骤 10A：三条恢复路径的 happens-before 证明

> 对应 `docs/koala_gc_cms_v1.md` §3.1「恢复同步证明」。本文只论证 STW 期间 GC 的写入
> 与 mutator 恢复后的访问之间的顺序；10B 并发标记窗口内的同步不在本文范围。
> 记号：`sb` = sequenced-before，`sw` = synchronizes-with，`hb` = happens-before，
> `mo` = `gc.nstopped` 上的修改顺序（modification order）。

## 1. 前提

| 编号 | 前提 | 依据 |
|---|---|---|
| P1 | `gc.nstopped` 是唯一的停止门控字：低位为停止计数，`GC_GATE_CLOSED` 为关门位 | `gc.c` |
| P2 | 门控字上的所有修改都是 RMW：进入、离开、关门均为 `acq_rel` CAS，开门为 `acq_rel` `fetch_and` | `kl_enter_safepoint`、`leave_safepoint`、`gc_wait_stopped`、`gc_start_world` |
| P3 | 关门 CAS 只在计数恰好等于 `kl_p_count()` 且未关门时成功；计数大于参与者数直接 panic | `gc_wait_stopped` |
| P4 | 关门期间不允许新的进入（panic），离开必须等待开门 | `kl_enter_safepoint`、`leave_safepoint` |
| P5 | 每个 P 同一时刻最多登记一次停止；进入与离开严格配对 | `safepoint.h` 配对契约，10A.2-A 的中止测试 |
| P6 | GC 的阶段发布（`gc_switch`、`gc_finish_batch`）全部发生在关门之后、`gc_start_world` 之前 | `gc_thread_main`、`gc_do_collect` |
| P7 | 停止登记期间不触碰任何 koala 对象、不分配 | `safepoint.h` 契约 |
| P8 | C 侧 poll 前后有编译器屏障，poll 之前的普通访问不会被移到缺页之后，反之亦然 | issue 160，`c_poll_order` |
| P9 | `gc.nstopped`、`gc.active`、`gc.state` 均为 lock-free，futex 字 4 字节对齐 | `gc_init` 中的检查 |

## 2. 两个通用引理

### 引理 A（停止之前的 mutator 写入 hb GC 的 STW 工作）

设 mutator M 在第 k 轮中以 RMW `E` 进入停止集，GC 以 CAS `C` 关门。

1. 由 P3，`C` 读到的值计数为 n，且由 P4、P5，第 k 轮的 n 个停止登记都已写入，`E` 在 `mo` 中先于 `C`。
2. 由 P2，`E` 之后、`C` 之前的修改都是 RMW，它们都在 `E` 的释放序列中（C11/C++20 定义：释放操作之后的 RMW 序列）。
3. `C` 是 acquire，且读到该释放序列中的值，因此 `E sw C`。
4. M 在 `E` 之前的所有访问 `sb E`，所以 `hb` GC 在 `C` 之后的全部 STW 工作。

### 引理 B（GC 关门期间的写入 hb mutator 恢复后的访问）

设 GC 以 `fetch_and` `O` 开门，M 以 CAS `L` 离开。

取 `O` 为 `mo` 中位于 `L` 之前的**最后一次**开门（M 的登记之后至少有过一次关门，否则无需同步）。不要求 M 在两轮之间重新登记：同一次登记可以跨越多轮（HB-07b）。

1. 由 P4，`L` 只在读到未关门的值时成功。设 `L` 读到的值由修改 `X` 写入，`X` 在 `mo` 中先于 `L`。
2. `X` 不可能早于 `O`：若是，`L` 与 `X` 之间隔着 `O`，违反 RMW 读取 `mo` 中紧邻前驱的原子性。所以 `X` 就是 `O`，或在 `O` 之后。
3. `O` 与 `L` 之间不存在关门：若有关门 `C'`，其后必有一次开门才能让 `L` 读到未关门值，与 `O` 是最后一次开门矛盾。因此 `O` 到 `X` 之间只有其他 P 的进入与离开，它们都是 RMW（P2），全部属于 `O` 的释放序列。
4. `O` 是 release、`L` 是 acquire 且读到 `O` 的释放序列中的值，因此 `O sw L`。
5. 由 P6，本轮 GC 的阶段发布、结果写入、STW 期间的堆写入都 `sb O`；更早各轮的写入经各自的开门与下一轮的关门 CAS（acq_rel）传递，也 `hb O`。因此它们全部 `hb` M 在 `L` 之后的访问。

推论：`leave_safepoint()` 末尾的 `gc_phase()` acquire 读必然读到 `O` 之前发布的阶段或更晚的值（写读一致性）。这次读本身不提供额外同步，同步来自 `O sw L`；它只是 §3.1 所要求的“首次分配或写屏障之前对 `gc.state` 的 acquire 观察”。

## 3. 三条恢复路径

### ① SIGSEGV 慢路径（解释器/JIT/调度循环的 poll）

`poll 缺页 → segv_handler → safepoint_slow → kl_enter_safepoint (E) → 等待 gc.active 为 0 → leave_safepoint (L) → gc_phase()`

- 进入：由 P8（C 侧）与 JIT 机器码顺序（`emit_poll` 先发布 `stack_top` 再读 poll 页，对象引用总是直写内存，见 `issues/done/issue-160.md`），poll 之前的访问在程序顺序上先于处理函数中的 `E`。由引理 A，它们 `hb` STW 工作。
- 恢复：处理函数经 `leave_safepoint()` 走门控离开，由引理 B 获得同步。**`gc.active` 只是唤醒条件，不承担 HB**；文档 §3.1 中“经 `gc.active` acquire 恢复”的表述被门控同步取代并加强。
- 处理函数读到 `gc.active == 0` 直接返回的情况，分三层说明：
  - **原子观察（C 内存模型）**：返回时本 P 没有登记停止，所以不会有 GC 在本 P 运行时关门（P3）。返回本身不访问堆，**安全性不依赖** `gc.active` 读到什么值。
  - **缺页重试**：返回后重新执行 poll 读。页已恢复可读就继续运行；仍受保护就再次缺页，重新进入慢路径。
  - **平台保证（不属于 C 内存模型）**：`gc_stop_world()` 先 release 写 `active = 1` 再 `mprotect`；`gc_start_world()` 先恢复页、开门，最后写 `active = 0`。“缺页后终将读到 1，或页终将恢复可读”依赖 Linux `mprotect` 的 TLB 失效与 futex 语义，只关系到**进展性**（不会无限重试），不关系到 HB。
- 信号安全：路径上只有原子操作、futex 和 errno 保存，无锁、无分配。

### ② 主动停止（阻塞系统调用、调度器 idle、`wait_process` 等）

`kl_enter_safepoint (E) → 阻塞 → kl_leave_safepoint → leave_safepoint (L) → gc_phase() → kl_safepoint_poll()`

- 进入：由 P7，登记期间不访问堆；登记之前的访问由引理 A 保证。
- 恢复：§3.1 指出旧协议“只做 `nstopped` 减一 + poll，不保证读到 `gc.active` 的 acquire 值”。现在离开是等待关门位的 `acq_rel` CAS，由引理 B，GC 在开门前的所有写入 `hb` 离开之后的访问。
- 末尾 poll：开门之后可能立即开始下一轮，poll 让本线程在下一轮中走路径 ①，不越过新的 STW 访问堆。

### ③ ticket 等待者（`gc_collect_request`）

`持 gc.lock → 登记 ticket → kl_enter_safepoint (E) → cond_wait → 读结果 → 释放 gc.lock → kl_leave_safepoint (L)`

- 持锁进入不会失败：本 P 正在运行、不在停止集中，由 P3 门不可能关着。
- 结果的 HB 来自互斥锁：`gc_finish_batch()` 在锁内写 `freed`，`gc_publish_batch()` 在锁内推进 `gc.done`；等待者在锁内读取，因此看到本轮结果。
- 堆访问的 HB 来自门控：先释放锁、再经引理 B 离开（GC 在 STW 内可能需要 `gc.lock`，所以不能持锁离开）。离开同步的是**当前**周期的开门，与结果所属的周期无关；读结果和离开之间不访问堆（P7）。
- 跨周期：结果读取后、离开之前，下一轮可以把本 P 当作已停止并关门；本 P 等待开门后离开，由引理 B 看到下一轮的写入（HB-11）。

## 4. 确定性交错测试对照

全部位于 `test/test-c/test_gc_cycle.c`。测试钩子与 HB-07 的逐轮握手是 relaxed 原子；HB-04/10 的 `gt_step`、`gt_left` 是默认顺序原子，但 GC 的 payload 写入都发生在 mutator 能观察到的最后一次握手**之后**，被检查的读也在离开**之后**，所以握手不会替门控提供被证明的那条同步。HB-04、HB-12b、HB-11 另外检查恢复后对 `gc.state`（relaxed 读）与 `gc.stats.collections`（普通读）的观察，对应 §3.1 的“恢复后阶段观察”。

| 用例 | 覆盖 | 对应论证 |
|---|---|---|
| HB-03 | 关门前已离开的 mutator 不计入；GC 在其重新进入前不能关门 | P3、引理 A |
| HB-04 | 主动停止路径：关门后离开被阻塞，开门后看到 GC 普通写入与关门期间发布的 `GC_CO_MARK` | 路径 ②、P4、引理 B |
| HB-07 | 2000 轮跨线程进入/离开，每轮离开都看到本轮写入 | 引理 A、B 逐轮重复 |
| HB-07b | 一次登记跨越 50 轮，离开看到最后一轮写入 | 引理 B（取最后一次开门） |
| HB-10 | 3 个 P 同时离开，关门期间无一通过 | P4、引理 B |
| HB-11 | ticket 等待者在下一轮恢复，无死锁，结果各归各轮；恢复后看到第 2 轮的 `collections == 2` 与 `GC_DONE` | 路径 ③ |
| HB-12a | 不开门的 futex 唤醒不会放行 | P4 |
| HB-12b | 真实 SIGSEGV 路径停下，恢复后看到 GC 写入与 `GC_CO_MARK` | 路径 ① |
| 恢复后首次堆操作 | HB-04、HB-12b 恢复到 `GC_CO_MARK`：首次分配为黑色、两个 OBJECT 登记 NewBlackBuffer、首次引用写入登记 WBBuffer；HB-12a、HB-11 恢复到 `GC_DONE`：白色分配、无登记、屏障关闭 | §3.1 “首次分配/写屏障前的阶段观察” |
| 退出竞态（真实线程） | 请求线程通过无锁 `ready` 检查后由钩子暂停，另一线程执行 `gc_quiesce()`；恢复后锁内复查拒绝并中止，无 ticket、无新周期 | 10A.1 退出静止 |
| 10A.2-A 中止用例 | 超额停止、无配对离开、关门时进入、计数溢出均中止且门控字不变 | P3、P4、P5 |
| `c_poll_order` | `-O2` 下普通写入不越过 poll（含反向验证） | P8 |

测试通过只是辅助证据，结论以本节之前的论证为准（§3.1）。

**与原计划 14 类交错场景的对应**：原计划清单没有写入仓库，现存可追溯的编号只有上表与源码中的 HB-01、03、04、06、07、07b、10、11、12a、12b（HB-01 合并入 HB-12b，HB-06 合并入 HB-11）。HB-02、05、08、09、13、14 的原始定义无法从仓库或 git 历史恢复，因此本文**不声称**它们已覆盖。2026-12-15 起放弃原编号，10C 改按 `koala_gc_cms_v1.md` 中的“10C 验收矩阵”（30 项）验收。

## 5. 10A.3–10A.5 审计结论

### 5.1 阶段发布、`force_full`、锁与 Buffer 所有权（10A.3）

| 审计项 | 依据 | 结论 |
|---|---|---|
| 阶段转换合法性 | 全部经 `gc_switch()`，`gc_phase_valid()` 拒绝非法转换并 panic | 通过 |
| 阶段发布顺序 | FULL：sweep → finalize → 发布 `GC_DONE`（不读写 `force_full`：所有置位点都在 CMS 阶段内——`GC_MARK_ROOTS`（`gc_cms_begin` 按 `pressure_pending` 置位）、`GC_CO_MARK`（WB/NB 分配失败、压力请求）、`GC_REMARK`（STW-2 压力检查），FULL 周期中恒为 0）。CMS（含回退）：sweep → finalize → 清零 `force_full` → 发布 `GC_DONE`。全部在开门前 | 通过 |
| 进入 `GC_CO_MARK` | `gc_cms_begin()` 在 `gc.lock` 内按 `pressure_pending` 置位后再切阶段；`gc_register_request()` 在同一把锁内读阶段 | 通过 |
| `force_full` 单调性 | 置位均为 release（WB/NB 分配失败、压力请求、STW-2 压力检查）；清零只在 `gc_init()` 与 STW 内的 `gc_cms_finish()`；mutator 从不清零 | 通过 |
| STW-2 最终判定 | `gc_cms_finish_mark()` 停稳后重新 acquire 读取并决定路径；并发循环中的检查仅用于提前退出 | 通过 |
| WBBuffer 队列锁不嵌套 | 锁内只操作链表；`malloc` 在锁外；无回调、poll、`gc_collect` | 通过 |
| WBBuffer / NewBlackBuffer 所有权 | owner P 无锁追加；满后提交即移交 GC；NB 仅在 STW 交接；分配失败保留原 Buffer 并置位 `force_full` | 通过 |
| 大对象路径锁内登记新黑 | `gc_alloc_block()` 持 `gc.lock` 时 `gc_nb_push()` 可能 `malloc`；§2.3 只禁止 WB 队列锁嵌套，原路径已在锁内 `calloc`，锁内无 poll | 允许 |
| 写屏障调用者 | 仅 `eval.c` 字段写入与 JIT `kl_jit_set_field`，均不持锁 | 通过 |

### 5.2 `_mark` 契约、根集合与缓冲区生命周期（10A.4）

| 审计项 | 结论 |
|---|---|
| 白名单 | v1 为空；`gc_co_mark()` 只消费 filled WBBuffer、经 `gc_mark()` 置灰，不调用 `_mark`；全部 `_mark` 只在 STW 执行 |
| `_mark` 回调（全部 20 个） | 只调用 `gc_mark` / `gc_mark_value`；不分配、不回调用户代码、不进安全点、不修改对象、不持 WB 队列锁。dict/hashset/stack/deque/queue/linkedlist 遍历原生结构，加入白名单前必须另行审计 |
| ShadowStack 与 VM 栈 | `gc_mark_stack()` 扫描 CallFrame 链、`[stack_base, stack_top + max_call_args)`、全部 ShadowStack 槽位 |
| 原生函数参数可达 | 解释器与 JIT 调用原生函数时参数位于 `stack_top` 起的调用区，`ks->cf` 仍为调用方；JIT 自递归函数由 `emit_call_abs` 先发布 `stack_top` |
| 阻塞系统调用缓冲区 | os.c 8 处、fs.c 4 处、socket.c 9 处（`getaddrinfo`、`connect`、`send`、`recv`、`accept`、`sendto`、`recvfrom`、`_send_to_ip_from`、`_recv_payload_into`）：进入前取出指针/长度/fd/pid，停止期间不触碰对象；内核写入的 BYTES 块由参数槽保持可达，GC 不移动对象 |
| C 局部数组传参（`kl_call_cmp`） | 待确认，见 issue 161，不阻塞 10A |

### 5.3 启动、退出与模拟周期验收（10A.5）

| 验收项 | 覆盖 |
|---|---|
| 极小堆启动明确 OOM、不挂起 | `test/test-run/test_gc_tiny_heap_oom.kl`：3 种组合（1 P/`MAX=1`、4 P/`MAX=1`、4 P/`MAX=65536`），`timeout 20` 内退出码 134 |
| TValue 快照保护、替换后重新保护、独立 VALUES 指针 | `test_gc_shadowstack.c`：每个节点带独立整数编号（在 `_free` 中读取），VALUES 块经 `on_free` 钩子计数，按编号记录释放，每项独立清理基线，检查作用域退出后 ShadowStack 为空 |
| 启动窗口不回收、无 P 可分配 | `test_gc_cycle` startup 系列 |
| 退出前 GC 静止 | `test_proc` quiesce 用例、`test_gc_cycle` quiesce 系列 |
| 模拟周期正常/回退/多周期无漂移 | `test_gc_cycle` cycle、early、late、sequence、multi 系列 |
| 非法时机或无 P 回收中止 | `test_gc_cycle` die 系列 |

## 6. 对 10B 的边界


- 本证明只覆盖“关门期间”的 GC 写入。10B 中 STW-1 之后 GC 与 mutator 并发运行，此后 GC 的写入（灰色队列、颜色）不经过门控，需要 §3.5 的所有权协议与 STW-2 的缓冲区交接另行保证。
- 新增的恢复路径（例如新的阻塞点）必须经 `kl_leave_safepoint()` 离开，不得直接修改 `gc.nstopped`。
- 新的 C 侧 poll 点必须调用 `kl_safepoint_poll()`；新的 JIT poll 点必须先发布 `stack_top`，并保持“对象引用直写内存”的不变量。
