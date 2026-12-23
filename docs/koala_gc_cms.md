# Koala GC：并发标记清除（CMS）设计 v4.21

> 状态：**定稿草案，待实施批准**。本文档是 CMS 移植的权威方案；实施以本文档与源码事实为准。
> 前序分配器设计见 [koala_gc_alloc.md](koala_gc_alloc.md)，并发运行时见
> [Koala_Concurrency_Plan_zh.md](Koala_Concurrency_Plan_zh.md)。
> 实验分支 `origin/cms`（Dijkstra 插入屏障路线，方案见该分支 `docs/koala_gc_cms_v1.md`，
> 提交自称 "not for merge"）**不合入、不作为基线**；本方案吸收其工程件，对照见 §13。

## 0. 版本演进

| 版本 | 核心形态 | 结论 |
|---|---|---|
| v1 | Dijkstra 插入屏障 + Remark 重扫全部栈 | 撤回：停顿随协程数/堆大小增长，违背 CMS 目标 |
| v2 | SATB + park 时扫栈 / Remark 重扫 P 个运行栈 | 撤回：冗余扫描，挂起栈冻结不变式下不需要 |
| v3 | SATB + 惰性栈 + 新对象登记 remark_list + 屏障不豁免 | 修正：登记冗余（SATB 定理已保），不豁免使 Remark 随分配量膨胀 |
| v4 | SATB 删除屏障 + NEW 位豁免 + 新对象只黑不登记不扫描 + 惰性栈 + 并发清扫 | 被 v4.1 修订 |
| v4.1 | v4 + review 修订（搬移须 shade、seqlock 撕裂协议、栈扫描认领、全 malloc 存储延迟释放、card 栈成本更正） | 被 v4.2 修订 |
| v4.2 | v4.1 + malloc 存储 GC 块化清单（§8.5）+ 竞争读 nil 哨兵 + 节点/环头部快照 + 大对象 epoch 统一 + debug 影子卡表 + 选型结论 SATB（§16） | 被 v4.3 修订 |
| **v4.3** | v4.2 + 宿主已黑过滤取代 GC_F_NEW（M1）+ CO_MARK 终止须挂起栈扫完（S1）+ 快照位图校验取代影子卡表（S2）+ 三路径锁外 free（S3）+ 容器自换 GC 存储不动公共库（M2/M3）+ STW-1 清单（M5） | 被 v4.4 修订 |
| v4.4 | v4.3 + 扫完才置黑（A1，gc_scan 先黑后扫须改）+ 屏障查槽所在块颜色（A2，owner=存储块）+ perm/root 永不置黑更正（A3）+ 颜色原子写范围（A4）+ nil payload=0 前提 / 快照位图不入基准 / S1 等待上限（B1–B4） | 被 v4.5 修订 |
| v4.5 | v4.4 + dict entries 改可扫描块（C1，字节叶子与 A2 冲突）+ 屏障查「扫描单元」颜色（C3）+ 共享数组容量内 append 走屏障（C2）+ linkedlist 摘除免冗余 shade（C4）+ 措辞同步（D1–D3） | 被 v4.6 修订 |
| v4.6 | v4.5 + 快照位图扫全部 G 栈/旁路不改色/过滤 perm（E1）+ 容器改造两模式生效与 stw 零改动区分（E2）+ VERIFY 断言补 perm 过滤/无灰/新对象推理（E3）+ 措辞与开放项同步（F1–F5） | 被 v4.7 修订 |
| v4.7 | v4.6 + 步骤 4 review 修订：GC 线程取走式清扫（R1）+ 实时原子计数、禁整体覆写（R2）+ 大对象/空 span 分配盖 epoch（R3/G1）+ sweep-on-take 重入防护、归类锁序、CO_SWEEP 期 force_full 语义（G2–G7） | 被 v4.8 修订 |
| v4.8 | v4.7 + 4.3/4.4 实现对齐：sweep-on-take 拆两段（gc_span_get 锁内 as-is 摘链、gc_refill 锁外独占整 span 扫，G1 分层）+ G2 外层 span 归还 central 细节 + 每线程钩子深度断言 + 大对象 gc.lock 批量游标协议与判定/释放共享件 | 被 v4.9 修订 |
| **v4.9** | **本文档**：v4.8 + 步骤 0–4 全量 review 修订（2026-12-22）：seqlock 写侧 fence + 扫描侧 payload relaxed 读（R-A，§8.1/§8.2）+ ticket 结果 done_freed 快照（R-B，§7.4）+ 小对象清扫一次性摘链（R-C，§7.1）+ trigger 活体重算 relaxed 原子与 kick 窗口说明（R-D，§7.4/§9.2）+ 栈扫描自旋 pause + cms 范围约束写入 gc.h | 被 v4.10 修订 |
| v4.10 | v4.9 + 步骤 5.0 统计落地（stw1/stw2/fallback 计时与计数，§9.1）+ VERIFY 定位修订（2026-12-22 决策：验证设施不进正式版本）——debug/asan 编译期强制（`#ifndef NDEBUG`，含回退路径）、release 完全编译剔除、取消 `KOALA_GC_VERIFY` 运行时开关（§11.1/D-2/§14.3） | 被 v4.11 修订 |
| v4.11 | v4.10 + 步骤 5.1b 快照位图落地（2026-12-22，§11.3）：HashMap 指针集作旁路位图 + 独立遍历栈 + `gc_mark` 快照分支置于颜色检查前；STW-1 建位图 / Remark 末审计「快照可达⇒已标记」/ 回退路径只丢弃不审计；opt-in `snap_enabled` 至步骤 6（决策 B）；debug/asan 编译期、release 完全剔除 | 被 v4.12 修订 |
| v4.12 | v4.11 + 步骤 5.2 压力脚本补强落地（§11.2：双相位确定性基线 + 种子化随机 KOALA_GC 参数 + 输出 sentinel 校验）+ 栈扫描认领 stale-epoch 竞态修复（gh-150，§5：`kl_g_claim_frozen` CAS 成功后复检 `gc_epoch`，已当前则释放认领跳过，镜像切入通道双重检查） | 被 v4.13 修订 |
| v4.13 | v4.12 + gh-150 确定性白盒回归（§5/§11.2）：「CAS + 复检」提取为 `kl_g_claim_try` 内联助手（vm.h），`kl_g_claim_frozen`（co_p.c）在 epoch 预检/stack_base 过滤后调用，语义不变；`test_claim_stale_epoch` 10 断言用真实切入通道编排「epoch 落后→切入覆盖并发布→GC CAS 胜出→复检放弃」，负向对照成立（去掉复检恰 2 断言红） | 被 v4.14 修订 |
| v4.14 | v4.13 + gh-151 cms 退出挂起修复（§9.3/§11.2）：在途异步周期退出时仍需 STW 握手，但 `gc_fini_fast` 的 `pthread_join` 不入安全点、`kl_m_stop` 已抵消 worker 已停计数 → `gc_wait_stopped` 死锁；新增公开 `gc_quiesce()` 由 vm.c 在 `kl_m_stop` **之前**排空在途请求（关触发门 + 计入已停 + 等 done==requests），修正原「quiesce 语义并入 gc_fini_fast」（join 在拆除调度器之后，太晚）；C 白盒 `test_gc_quiesce_drain` 7 断言 + lit `test_gc_cms_exit_inflight.kl`（1/4P），debug ×150=0 挂起 | 被 v4.15 修订 |
| **v4.15** | **本文档**：v4.14 + 步骤 5.4 开放项测量回填（§11.2.2/§14 第 3/5/8 项，留档 results-5.4.md）：callgrind 隔离 debug VERIFY 成本（gc_verify_marked inclusive 占全程序指令 3.70%，≈0.28ms/周期 @10K live）与 stw JIT helper 单写成本（kl_jit_set_field 21.0 Ir/写 ≈1.96ns/写，cms 活跃屏障仅 +0.7–2.4%）；gdb 零代码改动开 snap 测 debug STW-1 量级（均值 +0.3–0.5ms、峰值 2–3.4ms）；S1 上限 50ms 实测 scan 峰值 ≤7.638ms（≥6.5× 余量未触顶）；步骤 5（5.0–5.4）全部完成 | 被 v4.16 修订 |
| **v4.16** | **本文档**：v4.15 + 步骤 6.1 dict entries GC 块化落地（§8.5/§10.2）：`DictEntries` + `dict_entries_type` 整块容量扫描（C1/M3）、`owner` + `entries_blk` 经 `gc_wb_store_ptr` 发布、set/del/resize/clear/fini 全写点接屏障、hash/fmt/foreach 回调前复制 + `kl_gc_protect*`；§14 第 2 项计数口径实测回填（entries 块 72 + 40·cap 字节计入 GC 堆，indices 仍 malloc 不计；2000 dict × 24 entry 微基准 +2004 块 / +≈2.6MB）；回归 lit `test_gc_cms_dict_satb.kl`（cms/stw × {4,1}P @512K）+ 压力脚本第三负载，三套 gate lit 739/0/1、压力三 profile ×40 基线 0/720 + 随机 0/360 | 被 v4.17 修订 |
| **v4.17** | **本文档**：v4.16 + 步骤 6.5 其余写点审计与 R6 复核落地（§3.3 A3 措辞更正 / §8.5 / §10.4，留档 results-6.5.md）：审计发现**存量追踪缺口**——`gc_scan`/`gc_expand` 只调 `tp->_mark`、不按 `_nfields` 兜底，而 `instance_mark` 仅由 `kl_new_type` 挂载，故 `kl_reg_type` 注册的静态 native 类型（re.Pattern、zlib.Decompress、binary.BinReader、socket 四地址类型）字段在 **stw/cms 两模式皆漏标**（最小复现：compile 后 churn+collect 读 groupindex → dict 断言 rc=134）；按 B 方案给 7 个静态类型补显式 `_mark`（不加 `_nfields` 兜底），并给发布后覆写写点接 `gc_wb_store`（zlib `_publish`/`_set_tail`、re `_pattern_init`）；R6「channel 缓冲/timer 堆」本仓不存在记 N/A，根/perm 写点由「STW-1 快照旧值 + §3.2 新值定理」确认无需屏障；新增回归 `test_gc_native_fields.kl`（5 用例 × 3 RUN），三套 gate lit 741/0/1 + C 18/18·18/18·17/17、koala 库自测 118/118 | 被 v4.18 修订 |
| **v4.18** | **本文档**：v4.17 + 步骤 6.3/6.4 collections 元素存储 GC 块化落地（§8.5/§10.4，留档 results-6.3.md / results-6.4.md）：Stack `Vector` → `TValue *array + capacity + size`；Deque/Queue `Ring` → 新增 TValue 专用 `GcRing`（`collections/gcring.h`，header-only，带 `owner` 供判色；**common/ring.h、vector.h 未动**，sqlite3 等外部消费者不受影响）；LinkedList 节点 malloc/free → GC 对象 `ll_node_type`，并**去 sentinel 改 NULL 终止双向链**。扩容/flatten 发布新块走 `gc_wb_store_ptr`、槽写走 `gc_wb_values_store`、移位走 `gc_wb_values_move`；pop 靠整块容量扫描免 shade；unlink **先 shade 值再改链且绝不 free**；迭代器 `_mark` 补 `gc_mark(cur)`；wrap 态 flatten 改换新块以避开 malloc 临时缓冲。§14 第 7 项计数口径实测回填（Stack/Queue/Deque **528 B/容器** = 16 槽头 + cap32×16；LinkedList **64 B/节点** = 16 + 48，24 元素/表 ⇒ 1536 B，为连续存储容器的 2.9 倍）。新增回归 `test_gc_cms_collections.kl` / `test_gc_cms_linkedlist.kl`（各 cms/stw × {4,1}P @512K）+ 压力脚本扩至 5 负载；三套 gate lit 743/0/1 + C 18/18·18/18·17/17、库自测 118/118、压力 `all 40` **0/1800**。另按 `origin/cms` 分支顺序修正 `koala_finalize` **存量退出窗口缺陷**（`gc_quiesce()` 前置到 `kl_fini_static_types()` 之前，消除在途 CO_MARK 读已释放类型元数据的 asan heap-use-after-free） | 被 v4.19 修订 |
| **v4.19** | **本文档**：v4.18 + 步骤 6 的 E2 记录补齐与分期边界裁定（§12「分期边界现状」/§14 第 6 项，留档 results-6.1/6.3/6.4.md 新增「GC 触发次数（E2）」节）。**E2 触发次数补测**：此前 6.3/6.4 只实测字节/块数、触发次数仅定性描述，现按 E2「每步记录 GC 触发次数与内存变化」补齐——`KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行、MAX=512K、显式 `gc.collect()` 驱动：collections **14/15**（cms 4P/1P）、linkedlist **16/17**、dict_satb **17/18**，stw 对照 14/15、16/17、16/18，**两模式 ±1 一致 ⇒ 存储改造对两模式同等生效**；cms 在 512K 下 1–2 次压力阀回退、stw fallback 恒 0；短程微基准自然触发仅 0–3 周期且 `used` 跨阶段累积，印证 6.1「小堆回归须用显式 collect 驱动周期」；pre/post 严格周期差需重建改造前的树（git 写操作），如实标注为「改造后基线」而非前后对比。**分期边界裁定（用户「先不放开」）**：6.2 hashset 暂缓 ⇒ 步骤 6 未完成，§11.2 全类型 cms 验收与「全写点接入」结论**继续不放开**，含 hashset 变更的负载不得纳入 cms 验收；§12 列明当前可纳入类型（class/list/dict/collections/linkedlist + 7 静态 native 类型）。经授权同步 `gc.h` 的 `gc_init` 前注释（原按旧范围把 dict/collections/linkedlist 列为未接屏障）为「已接屏障类型清单 + **仅 hashset 未接**、其变更负载不得纳入 cms 验收、§11.2 全类型验收仍关闭」；另更正 §12 可纳入清单笔误（7 个静态 native 类型实为 re.Pattern/zlib.Decompress/binary.BinReader/socket 四地址类型，非 exc/func/mod/task） | 被 v4.20 修订 |
| **v4.20** | **本文档**：v4.19 + 步骤 6.2 hashset 改用 dictmap 与全部 API 改造落地（§8.5/§10.2/§10.4/§12/§14 第 2·6·7 项，留档 results-6.2.md）。`HashSetObject.map` 由链式 `HashMap` 改 `DictMap`，set 即「value 槽恒 `no_value` 的 map」，删 `HashSetEntry` 与每元素 malloc/free；**`dictmap.c` 未改一行**（屏障 6.1 已接好，换底即继承），`common/hashmap.*` 未动。全部 API 改造：add/remove/`__contains__`/len/empty/clear/`_mark`/`_free`/迭代器 + 7 个集合代数（保留三分支控制流、body 收敛到 set 原语，快路径复用源 hash，回调前复制 + protect）；`hashset.c` 925→795 行、malloc/free 归零。**遍历顺序悬置项实证消解**：旧 `HashMap` 本就带 `ord_list` 保插入序，「100 元素乱序插入+删 1/3+重插 50」新旧序列**逐字一致**⇒**无可观测行为变化**，`hashset.kl` doc 改插入序属**文档纠正**而非契约收紧。**真实前后对比**（安装版恰为改造前实现，6.3/6.4 当时拿不到）：2000 集合×24 normal **2039→4039**（1→2 块/集合）、used **373.1KB→3.1MB**；每集合新增计堆 ≈1456 B；空集合零 entries；churn 后精确回基线、checksum 两侧一致。E2 触发次数（回归负载 @512K）**cms 12/13 ≡ stw 12/13**。新增回归 `test_gc_cms_hashset.kl`（4 RUN，全 API × hashset/seq/iter 三源 + 类元素回调风暴），三套 gate lit **744/0/1** + C 18/18·18/18·17/17、0 份 ASan 报告。**压力脚本扩至 6 负载**（第六负载即该回归，sentinel「hashset satb ok」+ 确定性 `sum:` 行）：`all 40` 三 profile 各基线 0/480 + 随机 0/240 = **0/2160**，cms≡stw 四配置输出**逐字一致**（sum=13555980）。**步骤 6 容器缺口全部闭合**；§11.2 全类型 cms 验收是否放开属独立决策，与 `gc.snap_enabled` 默认值翻转（决策 B）一并仍待拍板，`gc.h` 注释同步 | 被 v4.21 修订 |
| **v4.21** | **本文档**：v4.20 + **gc.c 退役**（用户拍板「4 测试换 gc_cms.c 底座 + 桩 + 钉 stw + 删除 gc.c」）。`src/runtime/gc.c`（1147 行）删除，`gc_cms.c` 成为**唯一 GC 实现**（stw + cms 双模式）。依据：gc.c 自步骤 0 起已不参与 libkoala 编译（仅留参照），仅剩 4 个 C 白盒测试直接编译它（test_gc / test_gc_shadowstack / test_proc / test_proc_asan），且测试只用 `gc.h` 公开 API + 自带调度器桩；nm 符号面对比 gc_cms.c 为超集，gc.c 的 no-op 桩（`gc_is_co_mark`/`gc_stack_scan_switch_in`/`gc_stack_wait_scan`/`gc_g_spawn_epoch`/`gc_wb_store_one`）在 gc_cms.c 的真实实现于 stw 模式全部惰性。改动：4 测试 CMake 换 `gc_cms.c` + 追加 `gcwb.c`；test_gc/shstk 各补 `kl_g_claim_frozen` 链接桩（返回 0，与既有 `kl_p_*` 桩同模式）；ctest 钉 `KOALA_GC_MODE=stw`（旧 gc.c 忽略该 env，gc_cms.c 尊重它；test_gc 的「单 P 调用线程收集」「on_collect 全停稳」「fork trigger」三条为 **stw 语义断言**，cms 下本就不成立，非缺陷）。**测试逻辑零改动**：试装 test_gc 43/43（debug ×6 + release NDEBUG）、shstk 9/9、proc 36/36、proc_asan 36/36 全过；test_proc 在 cms 模式下亦 36/36。三套 gate lit **744/0/1** + C **18/18·18/18·17/17**、0 份 ASan 报告、0 编译告警。本文档历史章节引用的 gc.c 行号（如 gc.c:471）指向 git 历史中的原实现 | 定稿草案 |

v4 相对 v3 另吸收 `origin/cms` 分支四项工程决策：`force_full` 资源耗尽回退、
`gc_ready`/`gc_fini_fast`（含 quiesce）启动/退出窗口协议、JIT 走 helper（替代「cms 关 JIT」）、
VERIFY 分级强制（§11）。屏障开关由 `gc.state` 派生，不另设 `gc_marking` 存储
（采纳分支的更简模型，替代 v3 的独立标志）。

## 1. 设计目标与范围

**唯一硬标准：停顿与堆大小、挂起协程数解耦。** 标记与清扫的主体工作量移到并发期，
STW 停顿只由「并发期间的引用变更增量」决定。

| 功能 | v4 选型 |
|---|---|
| 写屏障 | **SATB 删除屏障**：记录被覆写/删除的**旧引用**，**扫描单元已黑则跳过**（新对象即黑，§3.3） |
| 屏障缓冲 | P-local WBBuffer（与 MCache 同级），满时提交全局 filled 队列，GC 线程并发消费 |
| 并发标记 | GC 线程**持续展开灰队列**（全部类型），消费屏障记录；不是只攒记录 |
| 新对象 | CO_MARK 期间**只置黑**：不登记、不补扫（正确性由 SATB 定理保证，§3.2） |
| 栈 | 快照只扫运行中 ks；挂起栈 `gc_epoch` 惰性扫（双通道）；Remark 不重扫运行栈 |
| Remark | STW：只处理屏障增量 + 灰队收尾 + 漏网 epoch 的 ks |
| Sweep | **并发**：span epoch + sweep-on-take + 白色分配（§7） |
| 撕裂读 | 写侧 seqlock 三步写（作废→payload→tag）+ 扫描侧双读 tag + fence 校验（§8），不做 128 位原子化 |
| JIT | `OP_SET_FIELD` 统一 helper `kl_jit_set_field` → SATB 屏障，运行时开关，**不关 JIT** |
| 兜底 | `force_full`（缓冲耗尽/内存压力）→ 完整 STW 回退；`GC_FULL` 封装现有全流程 |
| 默认模式 | `KOALA_GC_MODE=stw`（默认）：现有路径**零改动**；`cms` 显式开启 |
| VERIFY | debug/asan 编译期强制（`#ifndef NDEBUG`，cms 周期含回退）；release 完全编译剔除，无运行时开关（§11，回应分支 D-2；v4.10 修订） |
| 快照位图 | debug/asan 编译期（§11.3）：STW-1 旁路成员集 + 独立遍历栈（不改色不占 gray_dq），Remark 末审计「快照可达⇒已标记」，回退只丢弃；步骤 6 前 opt-in（v4.11 落地） |

明确不做（后续独立评估）：分代（`age_threshold` 恒 255，普通对象每轮全量参与标记）、
多线程并行标记、TValue 128 位原子化、动态 pacing、切片级精确存活分析。

实验分支 v1 的教训（其文档 §8 自认）：白名单为空导致 CO_MARK 不展开任何对象、
Remark 承担全部标记闭包（D-1），停顿收益为零。**v4 从第一天起就并发展开全部类型**，
前置条件（全写点屏障、撕裂读协议、存储指针安全）在 §8/§10 正面解决，不靠延迟扫描回避。

## 2. 状态机与阶段规则

### 2.1 状态与转移

`gc.state` 改为 `_Atomic`（写 release / 读 acquire），六态：

| 状态 | Mutator | 分配颜色 | 写屏障 | 说明 |
|---|---|---|---|---|
| `GC_DONE` | 运行 | 白 | 关 | 静止态 |
| `GC_FULL` | STW | 不分配 | 关 | 封装现有全部 STW 流程（默认 stw 模式与 cms 回退共用） |
| `GC_MARK_ROOTS` | STW-1 | 不分配 | 恢复世界**前**随阶段生效 | 快照：根 + 仅运行中 ks 的栈 |
| `GC_CO_MARK` | 运行 | **黑** | **开**（由状态派生） | GC 线程持续展开灰队列 + 消费屏障记录 |
| `GC_REMARK` | STW-2 | 不分配 | 随阶段失效，记录强制收齐 | 只处理增量（§6） |
| `GC_CO_SWEEP` | 运行 | **白** | 关 | 并发清扫，epoch 保护（§7） |

合法转移：

```text
GC_DONE       → GC_MARK_ROOTS | GC_FULL
GC_MARK_ROOTS → GC_CO_MARK
GC_CO_MARK    → GC_REMARK            （灰队与 filled 队列空，或 force_full 提前结束）
GC_REMARK     → GC_CO_SWEEP | GC_FULL（停稳后查 force_full/压力，真则完整回退）
GC_CO_SWEEP   → GC_DONE              （无需第三次 STW，§7.4）
GC_FULL       → GC_DONE
```

- 复用现有 poll page + futex STW 握手，不搬 backup 的旧机制。
- **阶段发布必须先于恢复世界**：STW-1 恢复前发布 `GC_CO_MARK`；STW-2 收尾后、
  恢复前发布 `GC_CO_SWEEP`；清扫收尾发布 `GC_DONE`。mutator 恢复后不得观察到 STW 阶段。
- cms 模式下 GC 线程恒启用（**含单 P**）；stw 模式行为与现状完全一致。
- `GC_CO_MARK` 终止条件：① 灰队列空且 filled 队列空，**且所有非运行中 G 的
  `gc_epoch` 均已本周期**（挂起栈已在并发期扫完，S1——否则 Remark 要在停顿里
  扫挂起栈，违背 §1）；② `force_full` 置位（提前结束，不要求排空）。两者都只
  请求进入 STW-2，最终闭包由 STW-2 判定。
- **S1 等待上限（B3）**：①的「挂起栈扫完」可能久等——G 持续运行致 GC 拿不到
  认领时，设等待上限；超时仍未满足则按现有规则进 STW-2，剩余由 Remark 第 5 步
  兜底并计入统计（S1 的已知退化情况，不破坏正确性，只影响该次停顿量级）。

### 2.2 内存序契约（采纳分支 §3.1 模型）

| 数据 | 写方 | 读方 | 同步 |
|---|---|---|---|
| `gc.state` | GC 线程 | 全部 | release / acquire |
| `gc.mode` | 初始化线程 | 全部 | 初始化后只读 |
| `force_full` | 任意 P / GC | GC / P | release / acquire，周期内单调 |
| `gc.nstopped` | mutator | GC | 现有 acq_rel / acquire（停止门控，三条恢复路径的 HB 经此建立） |
| WBBuffer 内容 | owner P | GC | 队列锁或 STW 交接 |
| 对象颜色 | GC 线程（release）/ 分配方初始化 | GC 线程 / mutator 屏障（acquire） | `_Atomic`，M1 读黑过滤需 HB（§8.3） |
| 存储指针（`list->array`、dict entries、节点 `next`） | mutator | GC | release / acquire（§8.4） |
| ticket 与结果槽 | P / GC | P / GC | `gc.lock` |
| 分配计数估计值 | 多 P | 多 P / GC | relaxed，保持现状 |

三条恢复路径（SIGSEGV 慢路径、主动 `kl_enter_safepoint`、ticket 等待）的
happens-before 证明沿用分支 `koala_gc_cms_10a_hb.md` 的结论：均经 `gc.nstopped`
的 acq_rel RMW 建立同步；实施步骤 0 须复核该证明对 v4 阶段发布仍然成立。

### 2.3 按阶段规则总表

| 阶段 | 扫描 | 屏障 | 清扫 |
|---|---|---|---|
| `GC_MARK_ROOTS` | `root_list` + 全局 + **仅运行中 ks** 栈；白→灰入队，不递归 | 恢复前生效 | 无 |
| `GC_CO_MARK` | GC 线程独占：消费 filled 队列 + **持续展开灰队列（全部类型）**；扫冻结挂起栈 | 开：删除旧引用记入本 P buffer | 无 |
| `GC_REMARK` | 收齐全部 buffer → 标记/扫描增量 → 排空灰队 → 扫漏网 epoch 的 ks | 失效，记录收齐 | 无 |
| `GC_CO_SWEEP` | 无 | 关 | GC 线程锁内扫 central + mutator sweep-on-take（§7） |

颜色语义与现有 `GC_COLOR_*` 完全一致（白 1 / 灰 2 / 黑 3 / FREE 0），不新增颜色。
`GC_KIND_BYTES` 叶子直接白→黑不进灰队（现状保持）；String/Bytes/Tuple 语言层对象
有子引用，不是叶子。

### 2.4 GC_MARK_ROOTS（STW-1）处理清单与 GC_FULL 周期规则（M5）

STW-1 按序（`gc_stop_world` + `gc_wait_stopped` 后，堆冻结）：

1. flush 全部 MCache（归还 `mc.cur[]`、结算本地计数），ASSERT `mc.cur[]` 空；
2. 扫 `root_list`（逐个调 root 的 `_mark`，**模块对象须在此把全局槽值置灰**，
   S5 前提）+ 全局根；
3. 扫**仅运行中 ks** 的栈（认领协议，§5），白→灰入队，置其 `gc_epoch=本周期`；
4. debug 构建额外做快照位图标记（§11.3：扫**全部 G 栈**含挂起/runq，用旁路
   位图 + 独立遍历栈，**不改对象颜色、不用 gray_dq**）；
5. **恢复世界前发布 `GC_CO_MARK`**（屏障随阶段生效）。

**S5 前提**：`OP_GLOBAL_SET` 免屏障（§3.5）成立的前提是模块对象在 `root_list`
且 STW-1 直接调其 `_mark` 把全局值置灰（`gc_mark_roots`，gc.c:471）。若模块是
普通 GC 对象、STW-1 只置灰待并发扫，则豁免不成立，须给 `OP_GLOBAL_SET` 加屏障。
步骤 0 确认。

**GC_FULL 周期规则**：`GC_FULL`（默认 stw 与 cms 回退共用）同样执行 `cycle++`
并维护 span/large 的 sweep_epoch，否则下一轮 sweep-on-take 会误判。FULL 不做
并发清扫，但 sweep_epoch 推进与 cms 一致。

## 3. SATB 删除屏障

### 3.1 语义

并发标记期间，**覆写或删除老对象中的引用槽时，把旧引用目标记入当前 P 的
WBBuffer**（snapshot-at-the-beginning：快照时刻可达的对象本轮必须存活）。

```text
gc_wb_store(blk, slot, val):
    old = *slot                          /* mutator 本地读，自身写入一致 */
    if (state == GC_CO_MARK && !is_black(blk) && is_ref(old))
        wb_push(old.obj)                 /* 只记录，不改色；块已黑跳过，§3.3 */
    seqlock_store(slot, val)             /* 三步有序存储，§8.1 */
```

- **屏障只记录、不改色**：颜色转移全部由 GC 线程独占（消费记录时白→灰入
  `gray_dq`，非白跳过天然去重）。mutator 永不写已发布对象的颜色。
- **查「扫描单元」的颜色（A2/C3）**：`blk` 是**负责扫描该槽的那个 GC 块**
  （扫描单元），不是逻辑宿主。自扫描块（VALUES 块、实例对象、§8.5 改造后的
  dict entries 块）查自身颜色；由宿主 `_mark` 顺带遍历的存储查宿主颜色。
  List 元素槽在 `list->array` VALUES 块里，查 ListObject 会漏标——ListObject
  扫完变黑时 array 只是被置灰、尚未扫。`is_black(blk)` acquire 读，GC 扫完才
  release 置黑（§3.3/§8.3）。各容器的扫描单元见 §8.5。
- 引用提取与过滤复用 `gc_mark_value` 语义：`is_ref` 及 `is_intf` 且
  `tp_is_ref_type` 取 `val->obj`；过滤 NULL、perm/root、type 对象。
- **shade 与 store 必须同一无 safepoint 区间**：中间不得响应 GC 停顿。
- 重复记录无害（GC 消费时按颜色去重）；记录只增不删，允许保守过标记。

新增接口（`include/runtime/gc.h`）：

| 接口 | 用途 |
|---|---|
| `gc_wb_store(void *blk, TValue *slot, TValue val)` | 单槽覆写：shade 旧值 + seqlock 写入；`blk` 为**扫描单元**（list/stack/deque 传 VALUES 块、dict 传 entries 可扫描块、实例字段传实例对象，A2/C3，§8.5） |
| `gc_wb_store_ptr(void *owner, void **slot, void *val)` | 存储指针替换（`list->array`、dict entries、节点 next 等）：shade 旧存储块 + release 发布新指针；此处查**逻辑宿主** `owner` 颜色是对的——宿主黑说明旧块已被置灰 |
| `gc_wb_shade(void *blk, TValue *vals, size_t n)` | 显式批量着色区间旧值（删除、缩容截断、dict clear 等「只删不写」点）；同样查 `blk` 颜色过滤 |
| `gc_wb_shade_ptr(void *ptr)` | 显式着色单个底层块（换存储时 shade 旧块等） |
| `gc_wb_values_store(void *blk, TValue *slot, TValue val)` | values 数组单槽覆写，inline 转发 `gc_wb_store`（§8.5） |
| `gc_wb_values_move(void *blk, TValue *dst, const TValue *src, size_t n)` | 区间搬移：blk 未黑先 shade 目标区间旧值再 memmove（§3.5/§8.5） |

非 `GC_CO_MARK` 阶段全部退化为普通存储（一次原子 load + 不跳转分支）。

### 3.2 正确性定理（为什么新对象不登记、不扫描）

> mutator 在周期内能摸到的**老对象**必然快照可达（无弱引用、标记期不 free，
> 不可达对象没有任何途径被读到）。设白对象 W 快照可达，路径为 P：
> ① P 只经过老对象与根（P 是快照时刻的路径）；
> ② 老对象上的每次删除都被 SATB 屏障着色旧值；
> ③ 根（运行栈、全局）在快照步已整体着色；挂起栈靠冻结不变式等价于快照时扫
> （§5）；其后的删除不丢已着色对象；
> ④ 故 W 必被标记，**与 W 是否被塞进新对象、新对象是否被扫描无关**。
> 新对象自身黑色不死；其字段值要么快照可达（已保）、要么黑色新对象。闭环。

推论（v4 核心简化）：

- **新对象只置黑，不登记 remark_list、本轮不扫描**（否定 v3 与分支的 NewBlackBuffer）。
- **扫描单元已黑即跳过屏障**（§3.3）：新对象分配即黑、已扫完的老块也是黑，
  两者的删除都不破坏快照不变式；按块颜色判断（A2），与哪个 P 在写无关。
- 屏障审计漏点的兜底是 **VERIFY + 压力测试**（§11），不是运行时冗余扫描。

### 3.3 宿主已黑过滤（M1，取代 `GC_F_NEW`；v4.4 A1/A2/A3 修正）

屏障快路径在标记窗口内读**槽所在 GC 块的颜色**：块已黑则跳过 shade，否则记录
旧值。**不再需要 `GC_F_NEW` 位**（v4.3 删除该位）。

**A1 前提：扫完才置黑。** 现有 `gc_scan`（gc.c:489–495）是「弹出灰对象 → 先置黑
→ 再 `_mark`/遍历」。CMS 模式必须改为「扫描期间保持灰，`_mark`/数组遍历**全部
完成后**再 release 置黑」。否则 mutator 在扫描中途读到黑就跳过屏障，删除尚未
扫到的槽会漏标。STW 模式可保持先黑后扫（无并发读）。

**A2 前提：查扫描单元，不是逻辑宿主。** 见 §3.1：List 元素槽在 `list->array`
VALUES 块，查 ListObject 会漏标（ListObject 黑时 array 仅置灰未扫）。屏障一律
查槽物理所在块的颜色。

正确性论证（A1/A2 成立后）：

- 块置黑发生在 GC **扫描完成之后**（release）。mutator 以 acquire 读到黑，
  即保证该块扫描已结束，块内全部子引用都已置灰（进入快照保护）。
- 扫描**之后**才写入块内的边不属于快照路径；删除这条边上的旧值，不破坏
  「快照可达对象必被标记」的不变式——该旧值若快照可达，必由其它路径保护。
- 因此对黑块的覆写/删除/搬移一律无需 shade。两类块天然为黑：
  ① CO_MARK 期新分配对象（分配即黑）；② 已被 GC 扫完的老块。

收益（相对 `GC_F_NEW`）：

- **新对象豁免自动成立**：新对象即黑，无需额外标志位与清位时机。
- **已扫完的长寿命数组搬移免 shade**：对大 list 头插/搬移不再 O(n) 刷屏障记录，
  避免无谓触发 `force_full`（§3.5 搬移规则据此放宽）。

**A3 更正：perm/root 永不置黑。** `gc_mark` 对 `age >= age_threshold` 直接返回
（gc.c:412），perm 块 age=255 永不染色；`gc_mark_roots` 直接调 root 的 `_mark`
也不改 root 颜色。故 perm/root 块**始终非黑**，不存在「扫完即黑自动跳过」；
若接屏障则永不跳过（保守、正确）。Remark 消费记录时同样先过滤 perm/age 255（`gc_mark`
已如此）。v4.3 「perm/root 扫完即黑」的说法作废。

**6.5 审计更正（v4.17）：根/perm 写入并非必须接屏障。** 根在 STW-1 已被 `_mark`
遍历，被覆写的**旧值本轮必已标记**；**新值**按 §3.2 定理必为「快照可达」或
「黑色新对象」，亦必已标记。故 `modobj.values`、`DbgCbRoot.fn` 等根写点维持
普通存储即正确——原文「对其写入永远走屏障」是**充分而非必要**条件（保守接入
亦正确，但非必要开销）。前提：根必须在 STW-1 被快照；若将来出现「CO_MARK 中途
才挂链且本轮不被扫描」的根，需重新评估。

代价与约束：

- mutator 需 acquire 读块颜色、GC 置黑用 release（§8.3：mutator **读**已发布
  块颜色但不写）。
- 读到白/灰（未扫完）时照常 shade，保守过标记无害；与 GC 并发置黑无竞争危险
  （多 shade 安全，少 shade 不可能——读黑必扫描已完成）。

### 3.4 P-local WBCache（吸收分支 gcwb 工程件；实现命名 WBCache，对仗 MCache）

- 每 P 一个固定 256 指针 buffer，与 MCache 同级，**malloc 非 GC 内存**
  （屏障可能在分配路径内，不得递归进 GC）；只有 owner P 写，快路径无锁无原子。
- 满时：先取替换 buffer（空闲池→malloc，锁外），再短锁提交旧 buffer 到全局
  filled 队列；所有权随提交转移。GC 线程并发消费后还池。
- **队列锁禁嵌套**：持锁期间禁止 `gc_collect`、safepoint poll、`gc.lock`、
  分配器锁、malloc/free、`_mark` 回调、等待 mutator。
- 池与 malloc 均失败：置 `force_full`（§9.1），保留旧 buffer 及记录，完成当前
  写入后走完整 STW 回退；**不等待 GC、不丢记录、不覆盖记录**。
- 刷入全局队列的时机：buffer 满、`gc_refill`（慢路径顺带）、park/安全点
  （可选优化，正确性不依赖）、STW-2 统一收取。**信号上下文不 flush**
  （`safepoint_slow` 可重入 malloc/锁）。
- 惰性栈扫描（§5）产生的根也走同一 buffer。
- G yield/park/迁移不转移 buffer 所有权（buffer 属 P 不属 G）。

### 3.5 免屏障写点（及理由）

| 写点 | 理由 |
|---|---|
| VM 栈寄存器写入 / move、调用实参 | 栈是根：快照已整体着色运行栈；挂起栈恢复前惰性扫；周期内新值来源受定理覆盖 |
| `OP_GLOBAL_SET`（模块全局槽） | 全局在快照步整体着色；其后覆写不丢已着色旧值；新值来源受定理覆盖 |
| 扫描单元已黑（含新对象）的写入 | 宿主已黑过滤（§3.3）：扫描已捕获其快照子引用，删除不破坏不变式 |
| 不可变对象发布后（str/tuple/bytes 内容） | 无覆写路径；审计确认 |

**搬移/重排：扫描单元未黑才须 shade**（v4.1 更正 + v4.3 M1 放宽）：并发扫描下
「引用集合无净删除」不成立——GC 正向扫数组时，元素从 k+1 搬到 k、k+1 随即被
覆盖，k+1 上指向该元素的边被无屏障删除即漏标（memmove 宽向量拷贝顺序不定，
右移同样可能漏）。故 reverse / sort 回写 / 插入腾位 / remove 左移在**扫描单元未黑**
时须对目标区间整体 `gc_wb_shade`（§10.1）；**扫描单元已黑**（新对象、已扫完的
长寿命数组）由 §3.3 自动跳过，`gc_wb_values_move` 原语只查一次扫描单元颜色。

## 4. 并发期对象分配

### 4.1 分配动作（两条路径）

| 动作 | 小对象（`gc_alloc_small`） | 大对象（`gc_alloc_block`） |
|---|---|---|
| 颜色 | `state == GC_CO_MARK` → 黑，否则白 | 同左（锁内） |
| sweep_epoch | 不需要逐槽 epoch（§7.2 论证） | `sweep_epoch = 分配时 cycle`（CO_MARK 期为旧周期、CO_SWEEP 期为新周期，§7.3） |
| 登记 remark_list / NewBlackBuffer | **否** | **否** |
| 本轮扫描 | 否 | 否 |
| 对其字段的写 | 屏障查扫描单元颜色：新对象即黑 → 跳过（§3.3） | 同左 |

- 小对象快路径在标记窗口内只多「一次 state load + 分支 + 置黑」，
  **无 buffer 写入、无锁**；这是 v4 相对分支（每次分配 `gc_nb_push`）的关键减负。
- 阶段读取必须在**最后一个可能触发 GC/safepoint 的操作之后**（分配慢路径可能
  跨周期），不得在分配入口缓存。
- 浮动垃圾：CO_MARK 期「分配后立刻死亡」的对象活到下一轮，标准取舍。

### 4.2 分配-初始化-发布协议（吸收分支 §3.4.1，路线无关）

1. **分配 → 最小可扫描状态（`_type` 及 `_mark` 会访问的字段）必须同一无
   safepoint 区间**；GC 线程并发扫描可能随时到达，对象可以未完成业务构造，
   但绝不能尚不可安全扫描就响应停顿。禁止用「跳过 `_type == NULL`」掩盖违规，
   应断言失败。
2. 对象头（颜色/flags）与 `_type` 先于任何对外可见的引用发布；native
   「先挂链再填充」写法审计纠正。
3. **无 P 线程限制**：CMS 周期内不得分配任何 GC 管理对象（含 perm/root），
   不得调用 `gc_collect()` 参与 STW 计数（ASSERT 拦截）。线程清单审计结论：
   运行时仅 GC 线程（`gc.c`）与 M 线程（`co_m.c`）两处 `pthread_create`，主
   pthread 即 M0；另有第三处 `libs/koala/sqlite3` amalgamation（`sqlite3.c`）
   自建线程，不分配 GC 对象、不参与 STW，实施步骤 0 复核确认。
4. **span 所有权转移无 safepoint**：central 摘除→登记 `mc.cur[]`、MCache 归还
   central 的区间内不得响应停顿；`gc_refill` 允许在归还完成后、重新取 span 前
   调用 `gc_collect()`（现有顺序保持）。
5. `gc_alloc_perm*` 语义不变，仅限有 P 线程；perm/root 永不置黑（A3，§3.3），
   对其写入接屏障则永不跳过（保守、正确）；根写点由「STW-1 快照旧值 + §3.2
   新值定理」保证正确，屏障非必需（6.5 审计更正，§3.3）。

## 5. 栈处理（gc_epoch 惰性扫描）

**非运行中 G 的栈冻结不变式**：G 挂起或可运行未运行期间栈内容不变，「恢复前扫」
等价于「快照时扫」。据此把栈扫描从两次全量 STW 中解放出来（「挂起栈」含 runq /
runnext 中尚未运行过的 G）：

| 场景 | 处理 |
|---|---|
| STW-1 快照 | 只扫**运行中 ks**（O(P×一个栈)）+ `root_list` + 全局；置其 `gc_epoch = 本周期` |
| 挂起栈（GC 线程通道） | CO_MARK 期间 GC 线程直接扫冻结挂起栈（无竞争），置 epoch |
| 挂起栈（切入兜底通道） | 调度器选中 next 后、切入前：`state == GC_CO_MARK && epoch 落后` → 扫 next 入本 P buffer，置 epoch |
| 周期内新 spawn 的 G | `gc_epoch = 本周期`（栈空；fn/实参在黑色 TaskObject 里，受 §3.2 定理覆盖） |
| Remark | 只扫 STW-1 后新增并在 Remark 前挂起的少量 G（快照时运行态已扫）；CO_MARK 终止已保证既有挂起栈扫完（S1）；**运行中 ks 不重扫** |

- 每个 ks 加 `gc_epoch` 字段；双通道互为兜底，恢复密集的负载由切入通道天然保完。
- **无 P 执行态 G（S4）**：正在 native/syscall、未持 P 的 G 既非冻结、也不被
  STW-1 运行栈扫描覆盖，且可能改写 ShadowStack。须保证它返回时经调度器重新取
  P → 走切入前扫描通道；或 STW-1 按运行态扫描。步骤 0 审计 native/syscall 进出
  路径，确认其栈改写不绕过两个通道。
- G 自身是 GC 对象（`task_type`）：根枚举须标记 G 自身 + 扫其引用字段与栈，
  两项独立职责。根枚举复用 `kl_p_mark()`（遍历 `sched.all`）；已完成 Task
  移出 `sched.all` 后按普通对象引用图判定。
- **栈扫描认领协议（v4.1 新增，防 use-after-free / 并发扫运行栈）**：GC 线程
  扫某 G 的栈前必须**认领**——对 `gc_epoch` 做 CAS（落后→本周期）或置 scanning
  位，成功才扫。两条竞争路径都要先认领或等待：① 调度器切入该 G 前（切入通道
  同样 CAS，失败说明 GC 正在扫，等其完成）；② G 运行结束 `release_exec` 回收
  栈区前（若 GC 持认领则等扫完）。否则 GC 会读到正被改写的栈、或已释放的栈区。
  **认领 CAS 后须复检 `gc_epoch`（v4.12，gh-150）**：切入通道不持 `sched.lock`
  更新 epoch/scanning，GC 线程「查 epoch 落后→CAS」之间切入通道可能已覆盖并恢复
  该 G；故认领 CAS 成功后复检 epoch，若已等于本周期则释放认领跳过
  （镜像切入通道的双重检查）。持 scanning 期间切入通道 CAS 失败而等待，epoch 不再
  变，复检稳定；否则 GC 会扫到已恢复/已完成 G 的被改写或已回收栈（低频 SIGSEGV）。
  「CAS + 复检」提取为 `kl_g_claim_try` 内联助手（vm.h，v4.13），`kl_g_claim_frozen`
  （co_p.c）在 epoch 预检/stack_base 过滤后调用，语义不变；白盒
  `test_claim_stale_epoch` 用真实切入通道确定性编排该窗口回归（负向对照成立）。
- **并发模式下 `kl_g_mark` 不直接扫栈**：G 作为 `task_type` 对象进灰队后，GC
  线程弹出调 `_mark` 时**不得**对运行中 G 直接 `gc_mark_stack`（会并发扫运行栈）；
  栈扫描统一走「epoch 认领 + 双通道」，`_mark` 只扫 Task 的非栈引用字段。
- 扫描范围与 `kl_g_mark()` 一致（CallFrame 链、VM 栈含 `max_call_args` 预留区、
  ShadowStack）；灰队/记录**只保存对象指针**，禁止缓存跨阶段的 `stack_base`、
  `CallFrame *`、`args` 地址；Remark 在 STW 内重读当前字段，`stack_base == NULL`
  跳过栈但仍扫 Task 其余引用。
- **帧残留缺陷已修（issue 158，`vm_clear_grown`，eval.c）**：`_new_frame` 对
  新增扫描范围内的残留旧引用槽清零已落地。步骤 0 复核**尾调用 / JIT 直接调用**
  路径是否同样覆盖；该缺陷 FULL/CMS 均受影响。

## 6. GC_REMARK（STW-2）处理清单

入口：GC 线程 `gc_stop_world()` + `gc_wait_stopped(P)`，堆冻结。**按序**：

1. **公共前置**（正常与回退共用，吸收分支 §3.1）：flush 全部 MCache（归还
   `mc.cur[]` span、结算本地计数；STW-1 的 flush 不能替代——并发期 mutator
   会重新取得 span）；`gc.lock` 内确定 ticket 截止值；**再次检查 `force_full`/
   内存压力**（某 P 可能在请求停顿后的最后一次写入才置位），真则走 §9.1 回退。
   进入后续步骤前 ASSERT 所有 `mc.cur[]` 为空。
2. **收齐记录**：消费全部 filled 队列 + 各 P 未满 buffer（原地消费后 reset，
   buffer 留给 P 下轮复用）。
3. **处理增量**：逐条记录——已黑跳过（黑即扫完，A1；CO_MARK 期已被 GC 消费扫过）；否则
   `gc_mark` + 扫描（`tp->_mark` / values 数组），子引用白→灰入 GC 灰队
   （世界停了，GC 独占队列直接 push），扫完置黑。记录指针全部有效
   （标记期无任何 free，延迟着色安全的前提）。已不可达的旧值扫了无害，
   只是浮动垃圾。
4. **排空灰队列**至不动点（循环 `gc_scan`）：世界停了不再产生新灰，有限堆必然终止。
5. **扫漏网 ks**：仅 STW-1 后新增并在 Remark 前挂起的 G（`gc_epoch != 本周期`）
   扫栈，再排空灰队。CO_MARK 终止条件已保证既有挂起栈扫完（S1），此处通常为零，
   **不随挂起 G 总数增长**。
6. **关屏障**（随阶段失效）；全局 `cycle++`（span/large 的 epoch 自然落后本周期，
   无需遍历逐 span 置位）；`gc.count` 清零、`nr_normal` 置 0（R2：此后新分配
   由 mutator 原子累加、存活由清扫逐块原子累加，收尾不得整体覆写）。
7. **发布 `GC_CO_SWEEP`，恢复世界**。

**没有**「重扫全部根/栈」、**没有**「新黑补扫」——这两项是分支 Dijkstra 路线的
配套补丁，SATB + 惰性栈下不需要（§3.2、§5）。

停顿量级 = 记录收取 + 增量扫描 + 灰队收尾 + 漏网栈，由 CO_MARK 期间变更量决定，
与堆大小、挂起 G 数无关（GC 线程已在并发期完成主体展开）。

## 7. GC_CO_SWEEP：并发清扫协议

### 7.1 所有权不变式

**任一 span 任一时刻要么在 central 链上（无人在扫），要么被唯一访问者独占
（某个 P，或正在扫它的 GC 线程）。** 不存在两个线程同时访问同一 span 的槽。

- **GC 线程（取走式清扫，R1；一次性摘链，review R-C）**：逐 size class **一次持
  `central[sc].lock` 把 partial+full 两链上全部落后 span 摘到私有 to_sweep 链**
  （`sweep_epoch == 本周期` 留在原链；摘下的 owner 记为 GC）。不得逐 span 从链头
  重扫——每扫一个 full span 都要走过整条已扫 partial 链，锁内 O(|partial|×|full|)
  阻塞 `gc_refill`/`gc_span_get`。G6 保证完备性不变：摘链后 central 不会再出现
  落后 span（mutator 取走即扫、盖戳后才归还）。放锁后逐个独占扫描（`bump` 以下
  槽位：FREE 跳过；`age ≥ threshold` 跳过；WHITE → 摘出垃圾槽；BLACK → 翻
  WHITE、`age++`、原子累加 alive）；
  置 sweep_epoch；`_free`/`on_free` 钩子、freelist 归还、实时扣计数都在
  **独占期（锁外）**执行（S3：钩子可能 malloc/拿锁，锁内调用有死锁与锁序
  风险）；扫完重新持锁按 nfree 归类回 partial/full/empty（G3：进 empty 需再持
  heap 锁，锁序 central → heap）。每批几个 span 让路一次；检查 `force_full`/quit。
  **不得「留在链上、放锁后 free」**：放锁窗口内 mutator 可经 `gc_span_get`
  取走该 span 并开始分配，与 GC 线程的 freelist 归还竞争 `freelist/nfree`；
  取走—扫描—归还协议下无需「放锁后从链表头重走」。
- **mutator（sweep-on-take，4.3 实现对齐）**：`gc_span_get` 慢路径**锁内摘第一个
  partial**（落后戳也 as-is 取走，owner 记 P；gcspan.c 不持 GC 颜色/钩子知识，
  G1 分层），放锁后 `gc_refill` 独占期若 sweep_epoch 落后即调 `gc_sweep_span`
  整 span 清扫（`_free`/`on_free`、freelist 归还、实时计数都在锁外，S3，与 GC
  线程同协议），盖戳安装 cur[sc]。仅 CO_SWEEP 会发出落后戳（cycle 在 Remark
  递增，CO_MARK 期 central 戳全等于当前周期）。
  **重入防护（G2）**：`_free`/`on_free` 钩子若违约分配 GC 内存会重入 `gc_refill`，
  外层扫完若 `mc->cur[sc]` 已被内层安装则不得覆写（否则内层 span 被丢弃泄漏）：
  外层 span 已扫已盖戳，经 `gc_span_put` 归还 central，使用内层 span；
  debug 以每线程钩子深度计数在 `gc_alloc_block` 入口断言无 GC 分配，契约写入 `gc.h`。
  **快路径零改动**。
- 被 mutator 取走的 span 都已在取走时扫过；full 链只有 GC 线程会扫
  （mutator 只从 partial 取，G6）；GC 线程走完 central（partial+full）+
  large_list 即清扫完成，不会漏。

### 7.2 白色分配为什么安全（逐情况）

| CO_SWEEP 期新白对象落在哪 | 为什么不会被本轮误杀 |
|---|---|
| P 持有的 cur span | 取走时已扫完（sweep-on-take），本轮不会再被扫 |
| 刚从 empty_ready 取的空 span | 取走时置 sweep_epoch=本周期（G1：`gc_span_get` 增加 epoch 参数、取出时盖戳，gcspan.c 不读全局 `gc.cycle`），无物可扫，之后归 P 独占 |
| 大对象 | `sweep_epoch=本周期`，清扫器 sweep_epoch 分支跳过 free（§7.3） |

因此**不需要** backup 的「sweep 期黑色分配 + 周期末合并翻白」。
小对象**不需要逐槽 epoch**：CO_MARK 期新对象是黑色，清扫器黑→白天然正确；
CO_SWEEP 期新白对象只落在「已扫/独占」span，清扫器访问不到。逐 span 一个
sweep_epoch 字段足够。

### 7.3 大对象：`large_list` 锁内逐块

GC 线程持 `gc.lock` 小批量处理（mutator 大块分配本就抢这把锁，天然互斥）。
**垃圾摘链在锁内，`_free`/`on_free`/free/扣计数在放锁后执行（S3）**。
实现（4.4）：`gc_co_sweep_large` 以游标分批推进（每批锁内至多摘
`GC_LARGE_BATCH=8` 个垃圾 / 看 `GC_LARGE_SCAN=64` 个节点），放锁后批量
free + `sched_yield`。**游标跨放锁窗口恒有效**：mutator 从不释放 GC 块
（只 append，且抢同一把 `gc.lock`），无人摘走游标所指节点；新生带本周期戳
被 epoch 检查跳过，故头到尾单趟必终止、无块被扫两次。判定与释放拆为
`gc_large_sweep_one` / `gc_large_sweep_free`，STW 版（`gc_sweep_large`，
stw 模式与 full 回退）与并发版共享。
**sweep_epoch 语义（v4.2 统一，R3）**：`cycle++` 在 STW-2（§6 第 6 步），故 CO_MARK 期
分配的大对象 sweep_epoch = 旧周期，CO_SWEEP 期分配的 sweep_epoch = 新周期（= 清扫时的本周期）。
**盖章发生在分配时**（v4.7 步骤 4 review：`gc_alloc_block` 置 `lg->sweep_epoch = gc.cycle`；
calloc 出来的 0 不是有效戳——不盖戳则 CO_SWEEP 期新生白对象被「先查 epoch 再查颜色」
判为落后而误杀）。
**先查 sweep_epoch 再查颜色**（顺序不可换：CO_SWEEP 期新生大对象白色且 sweep_epoch=本周期，
先查颜色会把它当垃圾杀掉）。`cycle`/`sweep_epoch` 均 uint32_t：相等比较且每周期重盖章，
回绕不会误判；GCHeader 高 32 位 reserved 留作扩展：

```text
if (lg->sweep_epoch == 本周期):  /* CO_SWEEP 期新生，白色 */
    计入 alive; continue        /* 绝不 free，也不翻色（已是白） */
/* 以下 sweep_epoch 落后：含 CO_MARK 期新生的黑对象与上轮存活对象 */
WHITE → 锁内摘链，锁外 gc_large_sweep_free（钩子 + free + 扣计数）
BLACK → WHITE, age++, 计 alive   /* CO_MARK 期新生黑对象在此翻白供下轮 */
```

### 7.4 计数与周期收尾（→ GC_DONE，无需第三次 STW）

- **实时原子计数（R2）**：每 free 一块原子扣 `used_size`；存活/old 逐块原子
  累加进 `nr_normal` 与 `stats.last`（sweep-on-take 使 mutator 也参与累加，
  `stats.last` 的清扫统计字段须原子）。**禁止收尾整体覆写**（`CNT_SET`
  used_size/count）：CO_SWEEP 期 mutator 仍在原子累加新分配，整体赋值会抹掉
  增量，used_size 偏小使触发点与 OOM 门失准。`gc.count` 清零在 Remark 停稳区
  （§6 第 6 步），不在 `gc_post_collect`。
- 收尾（清扫完成后，live 已定）：`trigger = max(min_trigger, live×(1+percent/100))`、
  按新 trigger `gc_span_release_empty()` madvise、stats/`on_collect` 钩子、
  发布 `GC_DONE`（原子 store）、加锁更新 ticket 结果并 broadcast（唤醒同步
  等待者；一个周期的 ticket 到清扫结束才完成，`gc.collect`/OOM 门等待随之
  变长，G8）。
- **trigger 活体重算（review R-D）**：cms 收尾时 mutator 已在跑，
  `minor_trigger`/`major_trigger` 的重算写与分配门读一律走 relaxed 原子
  （`CNT_GET`/`CNT_SET`），消除 C 层数据竞争；门读到旧值只影响触发时机一拍，
  下次 refill 即收敛，无需更强序。
- **ticket 结果快照（review R-B）**：`done` 发布时在 `gc.lock` 内同步快照
  `done_freed = stats.last.freed`；等待者读快照而非 `stats.last`——下一周期
  可能已 memset `stats.last`，被唤醒的等待者会读到 0。
- **CO_SWEEP 期置位的 `force_full` 不复位**（G4）：保留到下一轮 Remark 统一
  判定，作为下一轮的压力信号（下一轮直接回退 full GC）；复位仍只在 Remark/
  回退路径。
- 颜色不变式在每块扫完时局部成立，state 翻 DONE 后 mutator 分配行为不变（都是白），
  无需握手。
- **`on_free` 钩子线程上下文变化**：可能在 GC 线程、也可能在取 span 的 mutator
  上被调；「不得分配 GC 内存」约束不变，`gc.h` 注释更新。
- 年龄不变量：`age_threshold` 恒 255（分代关闭）；开启分代后不得复用本协议。

## 8. TValue 撕裂读与存储安全

TValue 16 字节（首字是 `tag`/`itab` 联合 8B + payload 8B），JIT/解释器均分两条
指令写，不做 128 位原子化。v4.1 用「seqlock 三步写 + 双读校验」正面解决（分支用
「可变对象一律延迟到 Remark」回避，代价是 D-1）。

### 8.1 写侧：seqlock 三步写（v4.1 更正）

「先 payload 后 tag」两步写在**引用→标量**转换时失效：payload 已是整数、tag 仍
是引用，扫描侧双读 tag 一致会把整数当指针标记而崩溃。改为三步：

```text
seqlock_store(slot, val):
    store_release(slot->tag, NIL_TAG)       /* 1. 先置 nil，发布「正在写」 */
    atomic_thread_fence(release)            /* 1.5 写侧 fence（R-A），见下 */
    slot->payload = val.payload             /* 2. 写 payload */
    store_release(slot->tag, val.tag)       /* 3. 发布新 tag */
```

**写侧 fence（步骤 0–4 全量 review R-A，2026-12-22）**：release store 只约束
**之前**的写，不约束其后的 payload 写。弱内存序目标（aarch64）上 payload 可能先于
nil 哨兵可见：扫描侧读到「旧 tag / 新 payload / 旧 tag」，双读校验通过但 tag 与
payload 不匹配（引用→标量切换时把整数当指针标记）。第 1、2 步之间必须插
`atomic_thread_fence(memory_order_release)`（即标准 seqlock 的 smp_wmb）；
x86 store 不重排，fence 编译为空，零开销。

**哨兵用 nil 的 tag，不用专用 `TAG_INVALID`（v4.2 更正，R1）**：写入窗口内
tag 短暂为 nil，此时别的 P 上 mutator 若并发读该槽（用户代码本身的数据竞争），
读到的是 nil 而非崩溃值——把「撕裂读」降级为「竞争读看到 nil」，与语言层数据
竞争语义一致，无需普通读路径自旋重读。仅 `GC_CO_MARK`（并发扫描活跃）期需
三步；其余阶段无并发扫描，退化为普通两步存储。intf 值首字是 itab 指针，同样
受本协议约束；「是否引用」需读 `itab->tp` 判定（§8.2）。

**适用范围收窄（S6）**：只有静态类型不固定的槽（intf/any/泛型擦除值）才可能在
引用↔标量间切换，需三步写；类型固定的引用槽用两步「payload→tag」即安全（tag
不会变成标量，竞争读最多标到新/旧对象之一，均安全）。**两步写安全的前提（B1）**：
nil 的 payload 必须为 0，扫描侧把 payload 0 作 NULL 过滤，否则「引用→nil」切换
时残留 payload 可能被当指针。语言层须明确：无同步的跨 P 读写是数据竞争，竞争读
可能看到 nil；JIT 不得对竞争读做超出「可能为 nil」的假设。

### 8.2 扫描侧：双读 tag 校验 + fence

GC 线程并发扫描每个槽：

```text
tag1 = load_acquire(slot->tag)
if (tag1 == NIL_TAG || tag1 非引用): 跳过   /* nil 哨兵 = 正在写，或本就非引用 */
payload = load_relaxed(slot->payload)       /* relaxed 读，双读校验兜底（R-A） */
atomic_thread_fence(acquire)                /* 保证 payload 读先于 tag2 */
tag2 = load_acquire(slot->tag)
if (tag1 != tag2): 跳过该槽        /* 正被并发覆写 */
否则按 (tag1, payload) 标记
```

**跳过不丢对象的论证**：槽正被覆写 ⇒ 写侧屏障已把旧值登记（旧值受保）；
新值要么快照可达（定理已保）、要么黑色新对象。两条路都闭合，跳过安全。
该协议适用于 VALUES 数组、dict entries 的 key/value、实例字段等一切并发可读槽。

### 8.3 颜色字段所有权（M1：mutator acquire 读、GC release 写）

- **颜色字段改为原子**（`_Atomic`，维持 16B 头布局，`GCHeader.color` 占 1 字节，
  gc.c:60）：GC 线程写颜色用 release，mutator 屏障读块颜色用 acquire（§3.3）。
- **A4 原子写范围**：仅 CMS 路径的颜色写改 `atomic_store_explicit`（白→灰、
  灰→黑、sweep/回退复位）；**stw 路径保持普通写，零改动**（用宏区分两模式），
  满足步骤 0「stw 默认路径原样通过」约束。
- **A1 置黑时机**：CMS 的 `gc_scan` 扫描期间保持灰，`_mark`/values 遍历完成后
  才 release 置黑（§3.3）；置黑 release 保证扫描效果先于颜色可见。
- mutator 只初始化**尚未发布对象**的颜色（白/黑分配），永不写已发布块颜色；
  对已发布块颜色**只读**（屏障过滤）。
- GC 线程不访问未完成最小可扫描状态的对象（§4.2 发布协议）。
- 颜色转移全部 GC 线程执行。flags 不再含 NEW（§3.3 删除）；
  `GC_F_SMALL`/`GC_F_ROOT` 仍由分配方初始化、只读。

### 8.4 存储指针与旧存储生命周期

- `list->array`（GC VALUES 块）替换：`gc_wb_store_ptr` shade 旧数组块
  （保活到本轮被扫，其内容即快照引用）+ release 发布新指针；扫描侧 acquire 读。
  旧数组是 GC 块，**本轮不 free**（sweep 才回收），并发扫旧数组安全。
  底层数组可被多个 List 共享（切片别名），不得假设单一所有者。
- **容器存储优先 GC 块化（v4.2 改向，v4.3 M2/M3，详见 §8.5）**：dict entries、
  collections 的 ring/vector/节点等 malloc 存储，其 `_mark` 被 GC 线程并发遍历，
  realloc/resize/fini/删除立即 free 会 use-after-free。**首选在容器层改 GC 块**
  （标记期不 free，旧存储自然活到 sweep，换块走 `gc_wb_store_ptr` shade 旧块，
  与 `list->array` 同机制，不改公共库）；延迟释放链表降为兜底，仅用于第三方 native。
  - **链式节点（R2 → M2）**：linkedlist 删除节点立即 free（`linkedlistobj.c:87/458`），
    GC 沿 `next` 遍历会走进已释放节点。节点改普通 GC 对象，`next` 走
    `gc_wb_store_ptr`；摘除经它置灰被摘节点即保护其 value（C4，无需另 shade）。
    hashset 改用 dictmap 开放寻址（§8.5），无链式节点，问题消失。
  - **环/向量整块容量扫描（M3，取代 R4 头部快照）**：deque/queue/dict 的 `_mark`
    按 GC 块**完整容量**扫描（与 list 现状一致），空槽保持 nil。GC 不依赖逻辑
    窗口，无需 head/size/capacity 的一致快照，R4 问题消失。代价：元素弹出/删除
    须把槽清成 nil（扫描单元未黑时按 §3.3 shade 旧值）。
  - **迭代器裸指针（R5）**：dict_iter/hashset_iter/linkedlist_iter 持 entry/节点
    裸指针，GC 块化只保内存在本轮有效，周期后仍悬空。**这是 mutator 侧既有缺陷，
    不属 CMS 修复范围，另开 issue**；CMS 只保证并发扫描安全。
- 原地紧凑（rehash）搬迁 entry：按 §10.2 屏障规则 shade 被覆写/清空的旧值；
  扫描侧对 entries 用 §8.2 双读协议，搬迁造成的瞬时重复/缺失由 SATB 兜底。
- sort 等带用户回调的路径：回调期间原数组保持不变（引用仍 GC 可见），
  malloc 临时数组无需保护；回写须对目标区间 shade（§10.1，扫描单元未黑时）。entry
  内部地址不得未经保护跨越用户回调（分支审计发现的现有缺陷，实施时按分支 §4.3
  规则修复）。

### 8.5 容器存储 GC 块化清单（v4.2 新增，v4.3 M2/M3 修订）

已核实的底层事实：`vector.c:30-33` 扩容 malloc 新块并**立即 free 旧块**；
`ring.c:20/32` 同样；`hashmap.c:126` rehash 立即 free `oldentries`；节点类容器
每节点单独 malloc、删除即 free。这些存储被 GC 线程并发 `_mark` 遍历，必须改造。

**M2 原则：不改公共库。** `vector.c`/`ring.c`/`hashmap.c` 也被编译器等非 GC 代码
使用，**改造放在容器层**：容器自己换 GC 存储块、自管节点，公共库保持原样。

| 容器 | 存储现状 | 并发 `_mark` 风险 | 改造方案（容器层） |
|---|---|---|---|
| dict（`dictmap.c`） | entries 数组 malloc/realloc | realloc 释放旧块后 GC 仍读 | entries 改**可扫描 GC 块**（`GC_KIND_OBJECT` + 内部类型 `dict_entries_type`，其 `_mark` 逐 entry 扫，C1）；换块走 `gc_wb_store_ptr`；整块容量扫描（M3）（**6.1 已落地**，§10.2） |
| hashset | 桶数组 malloc、每节点 malloc、删除 free | 桶/节点被读到已释放内存 | **复用 dictmap 开放寻址 entries（可扫描 GC 块，C1），消除链式节点**；无节点 free 问题 |
| Stack（`stackobj.c`） | ~~公共 Vector，`objs` malloc~~ → `TValue *array + capacity + size` | 释放后读 | **6.3 已落地**：容器自换 GC VALUES 块（不改 `vector.c`），与 list 统一；`stack_expand` 发布走 `gc_wb_store_ptr`，push 走 `gc_wb_values_store`，pop **免 shade**（整块扫描，残值仍覆盖） |
| Deque / Queue | ~~公共 ring，`objs` malloc~~ → `GcRing`（`collections/gcring.h`） | 释放后读；head/size/cap 不一致 | **6.3 已落地**：TValue 专用 GC 环（不改 `ring.c`）；整块容量扫描、空槽 nil（M3，无需头部快照）；wrap 态 flatten **换新块**而非 malloc 临时缓冲 |
| LinkedList | ~~每节点 malloc、删除 free~~ → GC 对象节点 + **NULL 终止双向链** | `next` 指向已释放节点 | **6.4 已落地**：节点改 GC 对象（`ll_node_type`，`_mark` 标 value + next），改链走 `gc_wb_store_ptr`；**去 sentinel**；unlink **先显式 `gc_wb_shade` value 再改链、绝不 free**（C4 细化，见下） |
| module values（`load_module.c:789`） | 加载时 malloc 一次，大小固定 | 加载完成后才发布即无并发风险 | **不需改造**，仅复核发布顺序 |
| str `offsets`/`cstr`、excobj traceback | malloc | `_mark` 不访问这些字段 | 不需改造 |
| bytes / str 的 `data` | 本身即 GC 块 | — | 不需改造 |

**C4 细化（6.4 落地）**：原方案「置灰被摘节点即保护其 value」依赖节点被重扫。
实现改为**显式 `gc_wb_shade(node, &node->value, 1)` 再改链**——不依赖节点颜色、
也不依赖它是否还会被扫描，语义更直接；节点本身**绝不 free**，由 sweep 回收，
故标记期不会出现「mutator 释放了 marker 正在读的节点」。

**GcRing 取舍（6.3 落地，M2 原则的具体化）**：`common/ring.h` 是 `void*` 环，
消费者含 sqlite3 等**不参与 GC** 的外部代码，GC 化会迫使所有消费者接受 GC 语义。
故新增 `collections/gcring.h`：**TValue 专用**、header-only、带 `owner` 字段供
`gc_wb_store_ptr` 判色。`GcRing` **内嵌**在 deque/queue 对象里（不是独立 GC 对象），
只有 `array` 指向的 VALUES 块是 GC 块。`__pkg__.toml` 无需改动（header-only）。
`common/vector.h` 同理未动。

**为什么优先 GC 块化而非延迟释放链表**：

- 标记期本就不 free 任何 GC 块，旧存储自然活到 sweep，无需另建延迟释放链表。
- 换存储时 shade 旧块即把其中引用带进快照，与 `list->array` 同一套机制，审计面小。
- 代价：这些存储计入 GC 堆，触发 GC 的计数口径变化（**6.1 已实测**，见 §14 第 2 项
  与 `test/test-bench/gc/results-6.1.md`：dict entries 块 72 + 40·cap 字节计入，
  indices 仍 malloc 不计；**6.3/6.4 已实测**，见 §14 第 7 项与
  `results-6.3.md`/`results-6.4.md`：Stack/Queue/Deque 528 B/容器、
  LinkedList 64 B/节点）；原地 realloc 扩展优化失效。

**屏障原语化**（GC 块化后 SATB 写点收敛到少数原语，降低审计风险）：

| 原语 | 语义 |
|---|---|
| `gc_wb_values_store(blk, slot, val)` | 单槽覆写：`blk`=扫描单元，未黑则 shade 旧值 + seqlock 写（§3.3，A2/C3） |
| `gc_wb_values_move(blk, dst, src, n)` | 搬移：`blk` 未黑才对目标区间整体 shade 后再 copy（§3.3/§3.5） |
| `gc_wb_store_ptr(owner, slot, newblk)` | 换存储块/改 next：查逻辑宿主 `owner` 颜色，shade 旧块 + release 发布新指针 |

**各容器的扫描单元（C3，屏障 `blk` 取值）**：

| 容器 | 扫描单元 | 说明 |
|---|---|---|
| list / stack / deque / queue | VALUES 块 | 自扫描，查自身颜色 |
| dict / hashset | entries 可扫描块（`dict_entries_type`） | 自扫描（C1），查自身颜色 |
| class 实例 | 实例对象自身 | 字段内联，自扫描 |
| linkedlist 节点 | 节点对象自身 | 自扫描（`ll_node_type._mark` 标 value + next）；改链查被改节点（`prev`/`at`）或链表本体（`first`/`last`）；**迭代器另须 `gc_mark(cur)`**——cur 可能指向已 unlink 的脱链节点（6.4） |
| modobj | 宿主（root，永不黑，A3） | values 由宿主 `_mark` 遍历；STW-1 快照旧值 + §3.2 新值定理 ⇒ 写入无需屏障（6.5 审计更正） |
| 静态 native 类型（re.Pattern / zlib.Decompress / binary.BinReader / socket 地址） | 实例对象自身 | 字段内联；**必须自带 `_mark`**——`kl_reg_type` 不挂 `instance_mark`，GC 只调 `_mark`、不按 `_nfields` 兜底（6.5）；发布后覆写接 `gc_wb_store` |

节点 `next` 指针复用 `gc_wb_store_ptr`，不再需要专用 `node_unlink`（M2）。
延迟释放链表降为**兜底**，仅用于不便 GC 块化的第三方 native 库。

## 9. 回退、压力与生命周期

### 9.1 `force_full` 完整 STW 回退（吸收分支协议）

触发：WBBuffer 池+malloc 均失败；内存压力（已结算 `used > max_size`，或大对象
`used + total > max_size`）。周期内单调置位（release），mutator 永不清零，
仅 GC 在 STW 收尾复位。

协议（STW-2 停稳后确认置位才执行）：

1. 丢弃全部 WBBuffer/filled 队列记录与 `gray_dq`（不展开任何对象）；
2. **颜色复位**：普通 arena span（仅 `i < bump` 已分配槽，FREE 跳过）与
   `large_list` 大对象一并置白；perm/root 不复位；
3. 按 `GC_FULL` 流程完整重新标记-清除（重新判定可达性，本轮新黑对象一并复位）；
4. 回退后仍执行 VERIFY（验证重标结果）；记录回退原因统计
   （`pressure_fallbacks`/`buffer_fallbacks`）；
5. 统一收尾（§7.4 同一套，不分别维护）→ `GC_DONE`。

置位后的等待窗口：mutator 完成当前写入即可，不再要求新增屏障记录
（不追加已满 buffer、不覆盖、不重试、不等待 GC）；安全基础是完整回退重判全图。
`gc_co_mark` 观察到置位立即提前结束，不以排空队列为进入 STW-2 的必要条件。

**统计落地（5.0）**：`GCCycleStats` 增 `stw1_ms/stw2_ms`（两次停顿的墙钟时长，
含停稳/恢复握手；stw 模式恒 0，其整段 `elapsed_ms` 即一次停顿）与 `fallback`
原因（0 无 / 1 压力 / 2 缓冲耗尽）；`GCStats` 增累计停顿与
`pressure_fallbacks/buffer_fallbacks`。原因判定在 STW-2 复位前读取：WBBuffer
耗尽随 `force_full` 一并置 `buffer_fault`（两者同复位），双因并存记 buffer
（更罕见、更有诊断价值）。经 `std/gc.get_stats` 与 `KOALA_GC_DEBUG=stats`
每周期输出暴露，供 5.3 停顿曲线与回退率取数。

### 9.2 `gc.collect()` 语义（回应分支 D-3）

**同步语义承诺：调用前已不可达的对象，返回前已被回收。**

- 静止态请求：启动一轮 cms 周期，调用者进安全点等待周期结束（ticket）。
- **周期进行中收到显式请求：等待当前周期结束后再追加一轮**，然后返回
  （不并入已开始的那轮——那轮快照在请求之前，满足不了承诺）。
- 压力请求：经 `force_full` 升级为完整回退（CMS 保留本轮新黑对象，合并普通
  周期可能释放不出空间）。
- trigger 触发的周期异步（`gc_cms_kick`：持 `gc.lock` 仅在无待服务请求时登记一次
  并唤醒 GC 线程，立即返回不等待）；周期进行中 `used >= trigger` 不启动新周期，
  只查 max 压力；trigger 周期末重算。**kick 窗口（review R-D）**：收尾先发布
  `GC_DONE` 再持锁发布 ticket `done`，两步之间 `used >= trigger` 的 refill 会
  因「有未服务请求」跳过 kick；该窗口漏掉的触发由下次 refill 重试补上，
  不丢正确性（trigger 只是 pacing）。
- **M6 等待与 pacing**：显式 `gc.collect()` 与 over-max OOM 门走同步 ticket，当前
  以 cond_wait 阻塞整个 M（简化实现：语义正确、无死锁——等待前已 `kl_enter_safepoint`
  计入停稳，GC 线程独立推进）；「挂起当前 G、不占住 M」的优化（B）已拍板暂缓
  （2026-12-22，可行性与重启条件见 [gh-149](../issues/issue-gh-149.md)）。cms 模式
  分配快过并发标记时 `used` 超 max 会频繁 force_full 退化为全量 STW，故 cms 用
  更低的 trigger 系数提前启动，并在基准统计回退率（§12 步骤 5）。

### 9.3 启动/退出窗口（吸收分支 gc_ready/gc_quiesce）

**公开生命周期 `gc_init` / `gc_ready` / `gc_quiesce` / `gc_fini` / `gc_fini_fast`**（2026-12-21 实施决策；
`gc_quiesce` 于 2026-12-23 由 gh-151 独立成公开函数）；原 `gc_stop` 更名为公开 `gc_fini_fast`
（fast-exit 收尾）。gc.h 移除 `gc_stop` 声明、新增 `gc_ready` / `gc_quiesce` / `gc_fini_fast`。
fast-exit 判定留在 vm.c（`kl_fast_exit_enabled` 为 static），不对外暴露。

- **`gc_init()`**（公开）：初始化并启动 GC 线程；触发门初始关闭（`gc.gate_open=0`）。
- **`gc_ready()`**（公开）：全部调度器 mutator 就绪（`kl_m_start` 完成）后开启触发门；
  此前分配达到 trigger 不回收，超 max 按既有 OOM panic。避免
  `gc_wait_stopped(n)` 等不齐未启动 worker 的死锁。
- **`gc_quiesce()`**（公开，gh-151）：在 `koala_finalize` 调 `kl_m_stop` **之前**排空在途
  收集请求。关触发门后若 `done < requests`，`kl_enter_safepoint` 把调用线程计入已停，
  在 `done_cond` 上等 `done == requests`，再 `leave_safepoint`。此时空闲 worker 仍在
  `idle_wait` 内计入已停（co_p.c）、已退出 worker 也计入（co_m.c），主线程加入即凑齐
  P 数，在途异步周期的 STW-1/STW-2 握手得以完成。**必须前置于调度器拆除**：
  `gc_fini_fast` 的 `pthread_join` 在 `kl_m_stop` 之后运行，worker 已停计数已被抵消，
  无法再凑齐停世界（原「quiesce 语义并入 gc_fini_fast」据此修正）。幂等（`gc.stopped` 已置即返回）。
- **`gc_fini_fast()`**（公开，原 `gc_stop`）：fast-exit 收尾，堆留给 OS、不逐对象释放。
  先永久关闭请求门，置 quit、join GC 线程（quiesce 已排空在途周期，线程 idle 即退出），
  随后断言空闲（`GC_DONE`、无 pending 请求/未消费结果/屏障记录/GC 队列，否则 panic），
  最后 `safepoint_fini`。幂等。原 `gc_quiesce` 的「严格前置断言 + 永久关门」留此处，
  「排空在途周期」前移到独立 `gc_quiesce`。
- **`gc_fini()`**（公开）：调 `gc_fini_fast()` 后 flush mcaches、遍历释放每个对象
  （`_free` hook）并 unmap arena。vm.c 正常退出调 `gc_fini`，fast-exit 分支调
  `gc_fini_fast`（由 vm.c 内 static `kl_fast_exit_enabled()` 判定）。
- **gh-151 退出挂起（2026-12-23 修复）**：cms 纯触发式并发周期负载（无显式 `gc.collect`）
  末次异步 kick 的周期在退出时仍在途，需 STW 握手；但 `gc_fini_fast` 的 `pthread_join`
  不入安全点、`kl_m_stop` 已抵消 worker 已停计数 → `gc_wait_stopped` 等不齐 P 数，
  与 join 互等死锁（低概率约 1/40，gdb 双线程栈坐实）。`quit` 仅在 `gc_thread_main`
  循环开头检查，救不了周期中途的 `gc_wait_stopped`。修复即上述 `gc_quiesce` 前置排空。
- 已知隐患待独立复现（分支记录，不混入 CMS 实现）：
  `KOALA_THREADS=4 KOALA_GC_MAX=1` 启动期击穿 min_trigger 保护。

**cms 触发模型（2026-12-22 修订，取代 12-21 的双增长阈值）**：非分代、整堆回收，
两级触发职责分离——
- **minor（并发周期触发，GOGC 式）**：`minor_trigger = clamp(live × (1 +
  minor_percent/100), min_trigger, major_base)`。增长系数统一走 `KOALA_GC_PERCENT`
  （默认 100 = 2× live，0..10000，非法 panic）；`percent` 字段与 `KOALA_GC_MINOR`
  已删除，stw/cms 共用 `minor_percent`（stw 的唯一触发同此公式，上限仍为 max）。
  达到它从 `GC_DONE` 启动一个并发周期；周期运行中不被 minor 重启。
- **major（full GC 压力阀，GOMEMLIMIT 式）**：阀**固定**在 max 的 80%
  （`GC_MAJOR_PERCENT`，不可配；`major_percent` 字段与 `KOALA_GC_MAJOR`
  环境变量已删除）。`headroom = max(max × (100 − 80)/100, min_trigger)`，
  `major_base = max − headroom`（headroom ≥ max 时取 max，硬上限接管）。
  `used ≥ major_trigger` → `gc_wb_force_full()`，周期在 Remark 回退 full
  STW——koala 明确不做 mark assist/pacing，压力阀直接替代。
  防抖动：回收后若 `live + headroom/2 > major_base`，阀推迟到 max 并 warn
  （每次状态迁移一条），live 回落后恢复 base。
- **硬上限 `KOALA_GC_MAX`**：超 max 即 force_full 并**等待一次回收回退**（ticket
  路径同时等运行中周期结束），回退后仍超才 panic。修复旧门仅在 `GC_DONE` 才
  等待、周期运行期直接 OOM panic 的缺陷（512K + 4P 压力间歇必现）。
- `major_trigger` 在 `gc_init` 即计算（此前未初始化恒 0）；minor 恒 ≤ major_base，
  保证并发周期先于压力点启动。回归：`test_gc_cms.c` 触发模型单测 +
  `test-run/test_gc_cms_pressure.kl`（512K、4P/1P）。

## 10. 写点审计清单（SATB 语义）

总规则：**老对象的引用删除/覆写 → shade 旧值**；**扫描单元已黑（含新对象）→ 跳过**；
快照已着色根（栈/全局）→ 豁免（§3.3）；搬移/重排在扫描单元
未黑时对目标区间整体 shade（§3.5）。
存储事实（list 共享数组、dict entries GC 块化（§8.5）、class 字段内联）沿用分支
§4.2–4.4 的源码审计结论，实施时逐条复核。**屏障接在底层物理写入点，上层
方法不重复记录**（如 dict 统一接 `dictmap_set/resize/del`，天然覆盖 setdefault）。

### 10.1 List（src/objects/listobj.c）

| 操作 | SATB 处理 |
|---|---|
| set / 切片别名写入（`OP_SEQ_SET*`） | `gc_wb_store`：shade 旧元素 |
| append / insert 腾位 memmove | 扫描单元未黑时对腾位目标区间整体 `gc_wb_shade`（§3.5）；**容量内 append 写入的槽可能在别名窗口内持有活引用，一律走 `gc_wb_values_store`（C2）；仅刚分配、对外未发布的新块才算纯插入** |
| remove / pop / 切片删除 | 扫描单元未黑时 shade 被移除元素 + 左移目标区间（`gc_wb_shade`） |
| 切片赋值收缩、truncate | 扫描单元未黑时 shade 被截断区间 + 搬移目标区间 |
| extend / 跨数组复制写入已有槽 | 扫描单元未黑时被覆写区间 `gc_wb_shade` 后再 copy |
| 扩容 | 新数组即黑，屏障自动跳过（§3.3）；`list->array` 替换走 `gc_wb_store_ptr`（shade 旧数组块，§8.4） |
| reverse / sort 回写 | 扫描单元未黑时对回写目标区间整体 `gc_wb_shade`；sort 回调期间原数组不变（§8.4） |
| clear | 扫描单元未黑时 shade 全部存活元素区间（批量删除），再置空 |
| 构造 / native 批量初始化 | 新对象即黑跳过（§3.3）；perm 数组禁止持有普通 GC 引用（构造时验证，沿用分支约束） |

VALUES 扫描按 GC 块大小遍历全数组（非 List 逻辑窗口），与现状一致；
切片级精确存活分析不做。

### 10.2 Dict（src/objects/dictobj.c + dictmap.c）

entries 改**可扫描 GC 块**（`dict_entries_type`，C1，§8.5），rehash 原地紧凑 +
可选扩容（换块走 `gc_wb_store_ptr` shade 旧块）。整块容量扫描（M3），空槽保持
nil。屏障 `blk` 传 entries 块（扫描单元，C3）。

| 操作 | SATB 处理 |
|---|---|
| 更新已有 value（原地覆盖） | `gc_wb_store` shade 旧 value |
| 插入新 entry | 插入无需 shade（空槽）；key/value 写入走 seqlock 存储（§8.1） |
| **删除（tombstone，key/value 置 no_value）** | **shade 旧 key + 旧 value**（SATB 管删除——与分支「删除零记录」相反） |
| rehash 原地紧凑（仅实际搬迁的 entry） | shade 目的槽旧 key/value + 源槽被清空的旧 key/value（key/value 是独立结构体成员，非连续 TValue，逐槽处理） |
| 删除触发缩容 | 删除本身按上行 shade；搬迁按 rehash 规则，不整体按删除豁免 |
| clear / fini | shade 全部 live entry 的 key/value（扫描单元未黑时）；旧 GC 块本轮不 free（sweep 回收） |
| 扩容 / indices 重建 | 无引用写入；旧 GC 块 shade 后本轮不 free（§8.5） |

用户回调边界：hash/equal 可执行用户代码触发 GC/resize；lookup 完成到
key/value 写入、屏障、indices/计数/version 更新全程无 safepoint；entry 内部
地址不得未经保护跨越回调（回调前复制 + `kl_gc_protect*`，回调后重验状态）。

**实现状态（6.1 已落地，2026-12-23）**：`DictMap` 增 `owner`（逻辑宿主，
`gc_wb_store_ptr` 查其颜色）与 `entries_blk`（扫描单元头），dense 数组 `entries`
指向块内 `e[]`；`dictmap_entries_alloc` 走 `gc_alloc` + `INIT_OBJECT_HEAD`
（`dict_entries_type`），`dict_entries_mark` 按 `capacity` **整块**扫 key/value
（M3；空槽 `no_value` 由 `gc_mark_value` 豁免）；换块统一经
`dictmap_publish_entries` → `gc_wb_store_ptr(owner, &entries_blk, b)`，旧块
shade 后本轮不 free（sweep 回收）；四处 `dictmap_init` 调用点传 owner。
回归 `test/test-run/test_gc_cms_dict_satb.kl`（cms/stw × {4,1}P @512K，含
Part B 类键 hash 回调风暴 + `update()` 合并）并接入压力脚本第三负载；三套
gate 与压力全绿，计数口径实测见 §14 第 2 项 / `results-6.1.md`。

### 10.3 Class（typeobj.c + OP_SET_FIELD）

| 操作 | SATB 处理 |
|---|---|
| `OP_SET_FIELD`（vm_ops.h） | `gc_wb_store` shade 旧字段值 |
| JIT 字段写入（jit.c `emit_set_field`） | 统一 helper `kl_jit_set_field` → `gc_wb_store`（采纳分支方案：非 rc_aware，调用前 rc_flush，`emit_call_abs` ABI；禁止保留原直接 store 造成重复写入） |
| 构造初始化逐字段赋值 | 新对象即黑跳过（§3.3） |
| native 直写 `InstObject->fields[]` | 同样接 `gc_wb_store`，审计发现的绕过点一律纠正 |

字段内联同一 GC 块、无存储替换，是最简单的并发扫描对象。

### 10.4 其余写点（v4 全量接入，不留「未改造类型」）

excobj / funcobj / modobj（values 覆写；大小固定无扩容，§8.5）/ hashset / collections /
TaskObject（`result` 写入）/ libs native 写点：步骤 2 逐一审计接入。
**凡 malloc 底层存储的容器（dict/hashset/deque/stack/queue/linkedlist）一律按
§8.5 在容器层 GC 块化**，屏障收敛到 §8.5 原语。
进度：**dict 6.1 已落地**、**hashset 6.2 已落地**（复用 dictmap，见 §10.2）、
**collections（Stack/Deque/Queue 6.3、LinkedList 6.4）已落地**（见下）。

**R6 运行时结构复核（6.5 已审计，v4.17，留档 results-6.5.md）**：全量 grep
`OBJECT_HEAD` / `gc_alloc_obj` / TValue 字段后逐结构定性——

| 结构 | 结论 |
|---|---|
| channel 缓冲 / timer 堆 | **本仓不存在**（「channel」仅指 GC 栈扫描通道），R6 该两项记 N/A |
| TaskObject.result | 已 `gc_wb_store_one`（步骤 3 B1-R）；fn/args 为 STW-1 快照根 |
| modobj.values / DbgCbRoot.fn | perm/root，STW-1 已 `_mark` 快照旧值 + 新值按 §3.2 必已标记 ⇒ 无需屏障（A3 措辞据此更正） |
| excobj / funcobj | excobj malloc 且无 GC 引用；funcobj 的 code/cfunc 为 perm ⇒ 无写点 |
| str / bytes / tuple / slice / range | 仅构造期写入，无发布后覆写（slice/range 三槽皆 int） |
| fs.File / fs.Path / os.Process / os.Raw* | 引用字段仅构造期写入；Raw* 仅 fd + Buffer，无 TValue |
| fs.Stat / binary.BinWriter / ByteOrder / zlib.Compress / collections.BitSet / co.Mutex | 字段皆标量或裸 C 存储，无 GC 引用 |
| **re.Pattern / zlib.Decompress / binary.BinReader / socket 四地址类型** | **持 GC 引用但为静态注册类型（`kl_reg_type`），原先无 `_mark` ⇒ 字段永不追踪（存量缺陷，6.5 已修）** |

**静态 native 类型的追踪前提（6.5 新增约束）**：`gc_scan`（gc.c）与 cms
`gc_expand` 都**只调 `tp->_mark`，不按 `_nfields` 兜底扫描**；`instance_mark`
仅由 `kl_new_type`（heap 类）挂载。故凡经 `kl_reg_type` 注册且持 GC 引用的
静态类型**必须自带 `_mark`**，否则其引用字段在 **stw/cms 两模式下都漏标**
（先于任何屏障问题；在漏标字段上加屏障无意义）。已补 7 个：Pattern(pattern,
groupindex)、Decompress(unused_data, unconsumed_tail)、BinReader(data)、
Ipv4Addr/Ipv6Addr(octets)、IpAddr(v4, v6)、SocketAddr(ip)。修复采用显式
`_mark`（B 方案），**不**给 GC 增加 `_nfields` 感知。

**发布后覆写写点（6.5 已接屏障）**：zlib `_publish`/`_set_tail`
（unused_data/unconsumed_tail，每次 decompress 都可能覆写）、re `_pattern_init`
（pattern/groupindex，二次 init 替换；Koala 侧禁止显式调 `__init__`，该路径
当前不可从源码触发，属防御性接入）。两处均**先构造新值再 `gc_wb_store`**
（屏障区无 safepoint，§3.1）。其余 native 写点为构造期赋值，按 §3.3 新对象
即黑豁免。

**collections 写点审计（6.3/6.4 已落地，v4.18，留档 results-6.3.md / results-6.4.md）**：

| 写点 | 原语 | 理由 |
|---|---|---|
| `stack_expand` / `gcring_expand` 发布新块 | `gc_wb_store_ptr(owner, &array, new)` | C3：owner 非黑时 shade 旧块，旧块本轮不 free |
| 拷入新块（expand / wrap 态 flatten） | **无屏障** | §4.1：CO_MARK 期新块生而为黑（black-new） |
| push / `gcring_push_back/front` / `__setitem__` | `gc_wb_values_store(array, &slot, v)` | C2：槽位复用，覆盖前 shade 旧值 |
| `gcring_flatten` 连续段下滑 / `insert` / `remove` 移位 | `gc_wb_values_move(array, dst, src, n)` | 目的范围旧值整体 shade 后再 copy |
| `gcring_flatten` wrap 态 | 换新块 + `gc_wb_store_ptr` | 避开 malloc 临时缓冲；新块黑 ⇒ 拷贝免屏障 |
| pop / `gcring_pop_front/back` | **无 shade** | 整块容量扫描（`hdr->size / sizeof(TValue)`），残值仍在快照内；nil 槽跳过 |
| clear / `gcring_clear` | `gc_wb_store_ptr(owner, &array, NULL)` | 丢块即 shade 整块元素，交给 sweep |
| `ll_link_back/front/before` 改链 | `gc_wb_store_ptr` | 发布新节点，shade 被覆盖的旧指针（`prev->next` / `next->prev` / `first` / `last`） |
| `ll_unlink` | `gc_wb_shade(node, &node->value, 1)` + 改链 `gc_wb_store_ptr` | **先 shade 值再改链，绝不 free**（C4 细化） |
| LinkedList `__setitem__` | `gc_wb_store(node, &node->value, v)` | 节点是 GC 对象，走对象字段屏障 |
| `_ll_clear` | `gc_wb_store_ptr(ll, &first/last, NULL)` | shade 首节点即由其 `_mark` 沿 next **传递保留全链与全部值** |

配套约束：三者 `_free` 全部删除（存储归 sweep）；`_mark` 分别为
`gc_mark(array)` / `gc_mark(ring.array)` / `gc_mark(first)`；
**LinkedList 迭代器（正/反向共用 `linkedlist_iter_mark`）除 `owner` 外必须
`gc_mark(cur)`**——cur 可能指向已 unlink 的脱链节点，不在链上，须迭代器自保。
fmt/`__eq__` 在回调前**复制 TValue**，避免回调期间槽位被并发改写。
`gc_alloc_values` 块零初始化（小块 `gc_span_alloc_slot` 内 memset、大块 calloc），
是「整块扫描 + pop 免 shade」成立的前提。

**退出窗口顺序（v4.18 修正，存量缺陷）**：`koala_finalize` 必须**先 `gc_quiesce()`
再做任何拆除**。原顺序把 `kl_fini_static_types()` 排在 `gc_quiesce()` 之前，
在途 CO_MARK 仍在扫描时静态类型元数据已被 main 释放，asan 报
`gc_mark_value <- instance_mark` heap-use-after-free（`test_gc_cms_exit_inflight.kl`
全套 lit 争用下 2/2 必现）。gh-151 当时只把 `gc_quiesce()` 挪到 `kl_m_stop` 之前
（修死锁），漏了类型拆除。现按 `origin/cms` 分支顺序前置到函数首行：
**静态类型清理、G 释放、`kl_m_stop` 的 stop-count 重平衡三件均不得与周期重叠**。

不可变对象（str/tuple/bytes）确认无发布后覆写路径。模块加载的「先挂链再填充」
按 §4.2 发布协议复核。**审计漏点由 VERIFY + debug 快照位图校验 + 压力测试暴露
（§11），记录级验收要求每条路径有单元测试——VERIFY 通过不能证明屏障完整。**

## 11. 正确性验证与测试

### 11.1 VERIFY（debug/asan 编译期强制，回应分支 D-2；v4.10 修订）

Remark 末尾（sweep 前）与回退重标后（§9.1 第 4 步）审计标记结果，断言所有可达
对象已黑、所有黑对象子引用非白；发现漏标立即 panic 并输出对象/类型/父块。

- **断言补充（E3）**：① 跳过 perm 与 age≥threshold 的块（A3：永不染色，否则误报）；
  ② 先断言此时**无任何灰对象**（A1 修正后 Remark 结束灰队必空，且全堆无游散灰块）；
  ③「黑对象子引用非白」对 CO_MARK 期新黑对象同样成立——按 §3.2 定理，新对象字段值
  要么快照可达（已标记）、要么黑色新对象，**新对象未扫描不是漏洞**。
- **实现（5.1a）**：不做第二次从根遍历，而用等价的全堆局部检查——「根引用皆黑 +
  全堆无灰 + 每个黑块子引用非白」归纳即得「可达 ⇒ 黑」。根侧查 root_list 引用与
  每个存活 G（`kl_p_mark`）；全堆侧遍历 central partial/full（STW-2 已 flush
  mcache）+ large_list，对每个黑块复用 `gc_scan_body` 在「校验模式」下查子引用
  （`gc_mark` 改为断言已黑、不改色不入队）。失败用 panic（非 ASSERT）以输出诊断。
- **debug/asan 构建：cms 周期强制**（含回退路径），`#ifndef NDEBUG` 编译期启用，
  无运行时开关，抓屏障审计漏点的主力。
- **release 构建：完全编译剔除**（v4.10 修订，2026-12-22 决策：验证设施不进正式
  版本）——分支 D-2 证明每周期强制 VERIFY 使 STW-2 至少翻倍；生产排查回到
  debug/asan 复现，正式版本不背任何 VERIFY 代码与开销。
- debug/asan 压力运行自动执行 VERIFY；release 压力无 VERIFY（脚本不再设任何开关）。
  VERIFY 只检查、不参与标记修复与回收决策。

### 11.2 测试分层（借鉴分支 test_gc_* 组织，断言按 SATB 重写）

| 层 | 内容 |
|---|---|
| 单元 | SATB 语义（shade 旧值/块已黑过滤/搬移块未黑须 shade）、**扫完才置黑（A1）+ 查扫描单元颜色（A2/C3）**、**perm/root 写入始终走屏障（A3）+ 锁外 free 后从头重遍历（S3）+ 无 P 的 G 返回补扫栈（S4）+ nil payload=0 过滤（B1）**、颜色 acquire/release HB、WBBuffer 提交/还池/耗尽、force_full 单调与回退、span epoch 与 sweep-on-take（锁外 free）、大对象 epoch 分支、seqlock 双读 tag 跳过、gc_epoch 惰性扫 + 栈扫描认领 + CO_MARK 终止须挂起栈扫完（S1） |
| 确定性交错 | 借鉴分支 test_gc_cycle 手法：GC 线程测试钩子编排「扫描中覆写」「停顿前最后一次置位」「quit 周期中途」等交错；**A1：扫描中途覆写尚未扫到的槽，断言旧值被记录；A2：ListObject 已黑但 array 未扫时删元素，断言不漏标；C1：dict resize 换块后旧 entries 内容受保护、单槽写在 entries 未扫完时不漏标；C2：切片别名共享数组，容量内 append 覆写别名窗口活引用，断言旧值被记录**；故障注入（buffer/chunk malloc 失败）驱动真实耗尽路径；**gh-150 回归（v4.13）：`test_claim_stale_epoch` 编排「epoch 落后→真实切入通道覆盖并发布→GC 认领 CAS 胜出」，断言复检放弃认领、scanning 归 0，另含正常认领/扫描发布/认领互斥对照**；**gh-151 回归（v4.14）：`test_gc_quiesce_drain`（7 断言）kick 后 GC 线程阻塞 `gc_wait_stopped`（唯一 mutator 未停），`gc_quiesce` 入安全点解锁并等 `done==requests`、回 `GC_DONE`、调用者离开安全点，另含空闲 no-op/关门/`gc_fini_fast` 后幂等对照** |
| 运行级 | cms 模式 class/list/dict 变更负载、outlive-main、trigger、tiny-heap OOM、gc.collect 同步语义（§9.2 承诺）、**退出在途周期排空（gh-151：`test_gc_cms_exit_inflight.kl` 纯触发并发周期、无显式 collect，末次异步周期在途时正常退出，1/4P，sentinel 校验）** |
| 压力 | `test/stress/gc_cms_stress.sh`（已落地，5.2 补强；6.2 起 **6 负载**：pressure / task_meta / dict_satb / collections / linkedlist / **hashset**）：**双相位**——确定性基线（512K/{4,1}P/percent100，保历史 0/480 可比）+ 种子化随机（KOALA_GC_PERCENT 50–200 / MAX 512K–2M / THREADS 1–4，第 3 参 seed 默认 146 可复现，逐次 `random_manifest.txt` 留档）；每次运行校验**退出码 + 输出 sentinel**（pressure「stress ok」/ task_meta「task meta ok」，捕获退出 0 但未跑完）；多 P 高分配 + 高覆写 + 大量挂起 G + debug/asan 自动 VERIFY；**asan 重复门槛 ≥×40**（gh-146 B4：~5% 周期尾断言 straddle 需 ×40+ 才稳定暴露，×6 不足），脚本默认 40、asan 自动抬到 40。随机相位曾暴露存量栈扫描竞态 gh-150（已修，§5）。6 负载 `all 40` = 三 profile 各基线 0/480 + 随机 0/240 = **0/2160**；hashset 负载另带确定性 `sum:` 行，cms≡stw 四配置输出**逐字一致**（sum=13555980） |
| 回归 | `./test-debug.sh` / `./test-release.sh` / `./test-asan.sh` 全量；**stw 默认路径每步必须原样通过** |
| 基准 | STW-1/STW-2 停顿时长 vs 堆大小/挂起 G 数曲线，对照 stw 基线；屏障/分配吞吐开销；helper 化 SET_FIELD 的 JIT 成本。**B2：停顿曲线必须关闭快照位图（§11.3 在 STW-1 做 O(堆) 完整标记，debug 数据不能当基准）** |

**验收标准（回应分支 D-1）**：STW-2 停顿与堆大小、挂起 G 数**无关**，
仅随并发期变更量增长；CO_MARK 完成主体标记闭包。任何「降低停顿」的表述
必须有上述曲线支撑。

**压力重复门槛（gh-146 B4 教训）**：低频时序竞态（如周期尾 `CO_SWEEP→DONE`
翻转跨多次原子加载的断言 straddle，约 5%）用 ×6 样本捕获不到；**asan 压力
验收门槛 ≥×40**（`test/stress/gc_cms_stress.sh` 默认 40、asan 下限 40，每
负载 ×{4P,1P}）。另：对并发翻转状态做多次独立加载的断言本身会误报，须改
单次快照后再断言（见 issue gh-146 缺陷 B4）。

#### 11.2.1 5.3 基准结果（release，2026-12-23，gh-146 步骤 5.3）

release 构建（VERIFY 与快照位图编译期剔除，B2），`test/test-bench/gc/run_gc_bench.sh`
矩阵 26 运行全过；原始数据留档 `test/test-bench/gc/results-5.3.md`。pause 单位 ms，
cms pause=stw1+stw2/周期，stw pause=elapsed/周期；f1=压力回退次数。

**A1 停顿 vs 活堆大小**（THREADS=1，MAX=64M，percent=100，churn 400 轮）：

| live | cms pause_mean | stw pause_mean | cms f1 |
|---|---|---|---|
| 10K | 0.054 | 1.349 | 0 |
| 50K | 0.077 | 2.067 | 0 |
| 100K | 0.079 | 4.091 | 0 |
| 200K | 3.970 | 7.319 | 2 |

**A2 停顿 vs 挂起 G 数**（THREADS=1，MAX=64M，churn 1200 轮）：

| gs | cms pause_mean | stw pause_mean | cms f1 |
|---|---|---|---|
| 0 | 0.027 | 1.216 | 0 |
| 200 | 0.026 | 1.322 | 0 |
| 1000 | 0.081 | 2.130 | 0 |
| 4000 | 6.317 | 8.256 | 4 |

**B 压力回退率**（cms，THREADS=4，活堆≈20% max）：

| max | cycles | f1 | 回退率 |
|---|---|---|---|
| 2M | 133 | 133 | 100% |
| 512K | 800 | 800 | 100% |

**C 吞吐**（@bench mean of 5，ms，代表性均值）：field_write jit0 ≈10.2–11.2、
jit1 ≈4.1–4.4（cms≈stw，JIT helper 较解释器快约 2.5×）；alloc cms jit1 max256M
3.31 vs stw 6.58（大堆 cms 周期少→更快），max8M cms≈stw；list_append cms≈stw（≈5–9）。

**结论（验收 D-1）**：并发 régime（无回退）下 cms 停顿 0.03–0.08ms，较 stw
（1.2–4.1ms）低约 25–50×，且随活堆 10K→100K、挂起 G 0→1000 **基本持平**——
STW-2 停顿与堆大小/挂起 G 数无关，仅随并发期变更量增长，验收成立。压力 régime
（200K 活堆 / 4000 G 于 64M，或小堆 2M/512K）触发 major 压力阀 full-STW 回退
（f1>0），停顿升向 stw——koala 不做 mark assist/pacing，压力阀直接替代，属预期。
小堆 minor≈major 触发，回退主导（B 组 100%），堆越小周期越频（512K 800 vs 2M 133）。
吞吐 cms≈stw，JIT helper 降低 field_write 成本约 2.5×。

**退出挂起修复（gh-151）**：A1 cms 纯触发负载曾在退出时低概率挂起（在途异步周期
STW 握手与 `gc_fini_fast` join 死锁），`gc_quiesce` 前置排空修复后矩阵 0 挂起。

#### 11.2.2 5.4 开放项测量回填（2026-12-23，gh-146 步骤 5.4）

零生产/测试代码改动的测量：callgrind 指令计数隔离成本（valgrind），gdb `tbreak
gc_cms_collect` 首周期入口 `set var gc.snap_enabled=1` 开快照位图（snap map 每周期
懒 init/fini，故安全；gdb batch rc=1 为其退出码，sentinel 与周期数核实负载完整）。
原始日志 /tmp/gc54（易失），关键数值留档 `test/test-bench/gc/results-5.4.md`。

**项 3（release VERIFY 策略，决策维持 v4.10）**：release `nm` 复核 `gc_verify`/
`gc_snap` 符号 0。debug 参考成本（callgrind，cms a1 live10K、21 周期、fallback 全 0）：
`gc_verify_marked` inclusive 76,060,242 Ir = 全程序 2,053,688,427 Ir 的 **3.70%**；
native debug 同负载 wall 0.16s 校准 → ≈5.9ms/全程 ≈ **0.28ms/周期**，约占 debug
stw2 均值 0.846ms 的 1/3；随活堆增长（100K live debug stw2 均值 4.634ms）。
VERIFY 成本集中于 Remark(stw2)，仅 debug/asan 参考，release 零成本。

**项 5（JIT helper 成本）**：callgrind（release stw jit1 max256M）`kl_jit_set_field`
inclusive 352,800,336 Ir / 16,800,016 次调用（write_loop 14M + `Cell.__init__` 2.8M）
= **21.0 Ir/写**（含内联 no-op 屏障 store）；field_write 实测 3.919ms/2e6 写 =
**1.96ns/写**，即 stw 单写成本主体是 helper 调用壳 + no-op 屏障检查（循环开销仅数
Ir）。cms 活跃 SATB 屏障增量仅 +0.7–2.4%（jit1：256M 4.015 vs 3.919、8M 4.101 vs
4.072）；jit0 解释器 5.19ns/写 → JIT+helper 快 2.6×。内联开关检查 / stw 直存快路径
可回收 helper 壳大部分成本，列后续优化（不入步骤 5）。

**项 8（S1 等待上限 + 快照位图 debug STW-1）**：S1 上限实现值 `GC_S1_WAIT_MS 50.0`
（B3）维持——实测 CO_MARK(scan) 峰值 release 全矩阵 4.609ms（a2 gs4000）、debug
7.638ms（gs4000）/5.516ms（live100K），距上限 ≥6.5× 余量、矩阵内从未触顶，滞后栈由
Remark 吸收，上限仅极端饥饿兜底。snap-on vs snap-off debug 停顿（ms，mean/max）：

| 负载 | stw1 off | stw1 on | stw2 off | stw2 on |
|---|---|---|---|---|
| a1 live100K | 0.130 / 0.594 | 0.498 / 1.999 | 4.634 / 7.474 | 4.408 / 4.866 |
| a2 gs1000 | 0.092 / 0.184 | 0.416 / 3.368 | 2.129 / 4.095 | 2.386 / 2.981 |
| a2 gs4000 | 0.286 / 0.657 | 0.768 / 2.382 | 14.243 / 27.059 | 14.912 / 27.169 |

snap 建位图使 debug STW-1 均值 +0.3–0.5ms（0.42–0.77ms）、峰值 2.0–3.4ms，量级
10⁻¹ms 均值 / 10⁰ms 峰值（debug -O0 口径）；stw2 无显著变化。不入生产基准（B2），
opt-in 至步骤 6（决策 B 维持）。

### 11.3 debug 快照位图校验（S2，取代影子卡表）

SATB 最大风险是屏障审计漏点（§10）。**影子卡表做不到这件事**：卡表只记录哪张
卡被写脏、不记录旧值，Remark 时卡里只剩当前值，无法判断旧引用是否被 shade；
且漏屏障的写点本就不标脏卡，恰好抓不到要抓的漏点。改用**快照位图校验**：

- debug 构建在 STW-1 额外做一次完整标记，把「快照时刻可达」的对象记入一张旁路
  位图（不参与正常标记决策）。**E1 实现约束**：
  - **遍历范围**：扫**全部 G 的栈**（含挂起、runq/runnext 未运行的），不止运行中
    ks——否则位图偏小，惰性栈通道漏扫时检查不出来；
  - **独立数据结构**：用旁路位图 + 独立遍历栈，**不改对象颜色、不用 `gray_dq`**
    （复用 `gc_mark` 会提前置灰/置黑，干扰 CMS 正常标记）；
  - **过滤规则**：断言时跳过 perm 与 age≥threshold 的块（A3：永不染色，否则误报）。
- Remark 末尾断言：**位图里每个对象都已被本轮标记**。这正是 SATB 不变式
  「快照可达 ⇒ 必被标记」，比 §11.1 VERIFY 更强——即使对象后来变成不可达的
  浮动垃圾，漏掉的屏障也会因「快照可达却未标记」被抓到。
- 与 VERIFY 互补：VERIFY 查「当前可达即黑」，快照位图查「快照可达即标记」，
  两者都过才算审计完整。release 构建零成本（不编译）。
- 故障注入：故意跳过某写点屏障，快照位图必须报漏，证明校验本身有效。
- **B2 基准隔离**：快照位图在 STW-1 做 O(堆) 完整标记，会显著拉长 STW-1；
  §11.2 的停顿基准曲线必须关闭它，debug 构建测出的停顿数据不能当生产基准。

**落地状态（步骤 5.1b，2026-12-22，设计升 v4.11）**：实现于 `gc_cms.c`，全部
`#ifndef NDEBUG`（debug/asan 编译期，release 完全剔除，与 VERIFY 同口径）：

- 旁路位图以 `HashMap` 指针成员集实现（`GCSnapNode`，entry 为首成员）：散列
  span 地址使真 bit 数组不可行，成员语义等价；每周期 init→build→check/discard→
  fini，无持久状态，`gc_fini` 兜底清理待决位图与遍历栈。
- `gc_mark` 增快照分支（`gc.snapshotting`），置于颜色检查**之前**（STW-1 已置灰
  的根仍入位图），只记成员 + 压独立工作栈，不改颜色、不用 `gray_dq`；与 VERIFY
  分支互斥（断言）。age≥threshold（含 perm）在分支前已过滤（A3）。
- `gc_snapshot_build()` 在 STW-1 `gc_mark_roots_cms()` 后、CO_MARK 发布前（世界
  仍停）：`gc_mark_root_list()` + `kl_p_mark(gc_mark)`（E1：遍历 `sched.all` 全部
  存活 G，非 CO_MARK 下 `kl_g_mark` 扫 meta+栈，挂起/runq 全覆盖），再抽干独立栈
  复用 `gc_scan_body` 展开子引用（BYTES/NOSCAN 只记不扫，镜像 `gc_mark` 资格）。
- `gc_snapshot_check()` 在 `gc_remark()` 末 VERIFY 之后：位图成员凡白色即 panic
  （对象/类型）。**回退路径只丢弃不审计**——`gc_reset_colors` 全量置白后从当前根
  重标，快照垃圾合法留白，审计会误报。
- **opt-in（决策 B）**：`gc.snap_enabled` 默认 0，白盒测试显式开启；步骤 6 前
  dict 等未接屏障容器的 cms 变更必然误报，步骤 6 完成后改默认开。无运行时环境
  开关。B2：release 基准天然不含位图（编译剔除）。翻转动作独立跟踪于 gh-152
  （2026-12-23 拍板：暂不解决）。
- 白盒故障注入：快照可达对象手动置白（等价绕屏障直写槽位漏 shade），审计必须
  panic，证明校验本身有效；正例断言建图不改色不入队、老生代/浮动垃圾不入位图。

## 12. 分阶段实施（每步可编译、可回归）

跟踪：实施前 `gh issue create` 占号 → `issues/issue-gh-<N>.md` + summary 索引段。

**两类改动须区分（E2）**：
- **屏障与状态机**（步骤 1/3/4 的 SATB、seqlock、CO_MARK/CO_SWEEP、gc_epoch）：
  仅 cms 模式生效，**stw 默认路径零改动**。
- **容器存储改造**（步骤 6 的 dict/hashset entries 可扫描块、stack/deque VALUES 块、
  linkedlist 节点 GC 对象）：**两种模式都生效**，是有意的行为变化——存储计入 GC 堆
  改变触发时机、hashset 改开放寻址可能改变遍历顺序/性能。须通过三套回归，并单独
  测量触发次数、内存与 hashset 性能（§14.7）。「stw 零改动」仅指屏障/状态机，不含
  容器存储改造。步骤 2 的 class（字段内联）+ list（`list->array` 本就是 GC VALUES
  块）只接屏障、不改存储，stw 零改动成立。

| 步 | 内容 | 主要文件 |
|---|---|---|
| 0 | 前置：issue 158 帧残留已修，复核尾调用/JIT 直接调用路径覆盖；`gc.state` 原子六态、颜色字段原子化（§8.3）、`KOALA_GC_MODE` 解析、cms GC 线程恒启用（含单 P）、`gc_ready`/`gc_fini_fast`（公开，含 quiesce）、HB 证明复核；**STW-1 处理清单与 GC_FULL 周期规则（§2.4）**；S4 native/syscall 无 P 执行态 G 栈通道审计；模块全局根扫描前提确认（S5）；**stw 路径零改动** + 三套回归 | gc_cms.c/gc.h/gcspan.h、vm.c、CMakeLists.txt（审计：eval.c、co/、modules） |
| 1 | WBCache 基础设施（原 WBBuffer，吸收 gcwb）：P-local buffer + filled 队列 + 空闲池 + force_full 骨架 + 故障注入钩子 ✅ | gcwb.c/h（新）、test_gcwb.c；force_full 置 gcwb.c，gc.c 消费留步骤 3/4 |
| 2 | **仅屏障原语 + class + list**（其他容器移步骤 6）：`gc_wb_*`（blk=扫描单元 + 块已黑过滤，A2/C3）+ seqlock 三步写（nil 哨兵，S6，B1 payload=0）+ 存储指针原子发布 + `gc_wb_values_store/gc_wb_values_move`；class `OP_SET_FIELD` JIT helper `kl_jit_set_field`（M4 审计全部 JIT 内联堆写）；list 全写点接入（搬移块未黑须 shade、共享数组容量内 append 走屏障 C2）。class 字段内联、list 数组本就是 GC 块，**不改存储** | gc.c、gc.h、vm_ops.h、eval.c、listobj.c、typeobj.c、jit.c |
| 3 | 状态机：STW-1 快照 / CO_MARK 持续展开（终止须挂起栈扫完，S1）/ REMARK 增量收尾；**`gc_scan` 改扫完才 release 置黑（A1）+ 颜色原子写（A4）**；`gc_epoch` + 双通道惰性栈 + 栈扫描认领协议；seqlock 双读 tag 扫描 | gc.c、co/co_g.c、co/co_p.c、vm.h |
| 4 | CO_SWEEP：取走式清扫（R1）+ span epoch + sweep-on-take（锁外 free，S3）+ 实时原子计数（R2）+ 分配盖 epoch（R3/G1）+ 周期收尾；force_full/GC_FULL 回退完整协议；gc.collect 语义（M6 挂起等待） | gc_cms.c、gcspan.c/h、gc.h |
| 5 | VERIFY 分级 + 快照位图校验（§11.3）+ 确定性交错/压力测试 + 三套回归 + asan + 停顿基准曲线 + **回退率统计（M6）**（**cms 负载限 class+list**，见分期边界） | test/、docs |
| 6 | **其他容器与写点**（机制完成后）：dict entries 改可扫描块 `dict_entries_type`（C1）+ hashset 复用 dictmap 开放寻址 + stack/deque/queue 容器自换 VALUES 块（整块容量扫描、弹出清 nil）+ linkedlist 节点 GC 对象 + 其余写点（excobj/funcobj/modobj/TaskObject/libs native）+ R6 运行时结构复核；不改公共 vector/ring/hashmap；**6.1–6.5 全部落地，容器缺口已闭合**；放开全类型 cms 验收属独立决策，见 §12「分期边界现状」 | dictmap.c、dictobj.c、hashset.c、collections native、linkedlistobj.c、objects/*.c、libs native |
| 后续 | pacing（M6 cms 提前触发系数）、JIT 内联屏障优化、分代评估（独立 issue）；迭代器裸指针失效（R5，独立 issue） | — |

步骤 2 只接 class + list 屏障（原语先行），按子步提交（原语 → class → list），
每子步带记录级单元测试。其他容器与写点在步骤 6（机制步骤 3–5 完成后）按类型拆子步
（dict → hashset → collections → linkedlist → 其余 → libs）。公共 vector/ring/hashmap 不改。

**分期安全边界（重要）**：步骤 6 完成前，dict/hashset/collections/linkedlist 等
写点尚未接屏障，SATB 对它们的删除/覆写会漏标。因此**步骤 3–5 的 cms 测试、VERIFY、
快照位图与压力负载一律限定 class + list 变更**；含其他容器变更的负载须等步骤 6
接入后再纳入 cms 验收。默认 stw 模式全程不受影响。步骤 6 完成后才放开 §11.2 的
全类型 cms 验收与「全写点接入」结论。该约束已同步写入 `gc.h`（`gc_init` 前注释，
2026-12-22 review）：cms 保持 opt-in，越界负载在并发标记下可能漏标（丢对象/UAF），
属已知分期边界而非缺陷；未接屏障写点的 debug 断言留待步骤 6 按类型接入时一并评估。

**分期边界现状（2026-12-23，6.2 收口后）**：
6.1 dict / 6.2 hashset / 6.3 collections / 6.4 linkedlist / 6.5 其余静态写点均已接屏障并实测，
**步骤 6 的容器缺口已全部闭合**（hashset 复用 dictmap 开放寻址，屏障随存储一并继承）。
§11.2 的**全类型 cms 验收是否放开属独立决策**：技术前提已具备，但在明确拍板前**继续关闭**，
与 `gc.snap_enabled` 默认值翻转（决策 B）一并独立跟踪于 gh-152（2026-12-23 拍板：暂不解决）。

当前已接屏障、可纳入 cms 负载的类型：class 字段、list 元素/slice、dict（含 kwargs）、
**hashset**、collections（Stack/Queue/Deque）、linkedlist、7 个静态 native 类型
（re.Pattern、zlib.Decompress、binary.BinReader、socket 四地址类型）。
cms 保持 opt-in，默认 stw 不受影响。

`gc.h` 的 `gc_init` 前注释**已同步**（2026-12-23，经授权）：列明已接屏障的类型（含 hashset），
并说明步骤 6 已无容器缺口、§11.2 全类型验收在明确放开前仍关闭。

## 13. 与 `origin/cms` 分支的对照

分支（提交 `62914525`，"CMS v1 experiment, not for merge"）是 **Dijkstra 插入
屏障**路线的自洽实验：插入屏障 + Remark 全量重扫根/栈 + 新黑补扫 + 可变对象
延迟扫描 + STW Sweep。其文档 §8 自认三大缺陷，v4 逐一回应：

| 分支缺陷 | 内容 | v4 的解决 |
|---|---|---|
| D-1 | 白名单为空，CO_MARK 只搬屏障记录，全部标记闭包在 STW-2，停顿收益为零 | CO_MARK 持续展开**全部类型**；前置条件（全写点 SATB、双读 tag、存储指针安全）正面解决（§3/§8/§10） |
| D-2 | 每周期强制 VERIFY，STW-2 至少翻倍 | debug/asan 编译期强制、release 完全编译剔除（§11.1，v4.10 修订） |
| D-3 | CO_MARK 期间 gc.collect() 并入已开始的轮，语义不成立 | 显式请求等当前周期结束后追加一轮（§9.2） |

核心机制对照：

| 维度 | 分支 v1 | v4 |
|---|---|---|
| 屏障 | Dijkstra 插入，记录新值，不判源色 | SATB 删除，记录旧值，扫描单元已黑过滤（M1/C3） |
| 新对象 | 黑 + NewBlackBuffer 登记 + Remark 补扫 | 只黑，不登记不扫描（§3.2 定理） |
| 栈 | 两次 STW 全量扫所有 G | 快照仅运行 ks + gc_epoch 惰性双通道 |
| Remark | 全量重扫根/栈 + 补扫 + 全闭包 | 只处理增量 + 灰队收尾 + 漏网 ks |
| Sweep | STW，与 Remark 同停顿 | 并发，epoch + sweep-on-take + 白色分配 |
| 撕裂读 | 延迟扫描回避 | seqlock 三步写 + 双读 tag 正面解决 |
| 屏障覆盖 | 仅 List/Dict/class 实验 | 全写点接入 |
| JIT | helper（采纳） | helper（采纳，屏障语义换 SATB） |
| 屏障流量 | 每次写入都记录（构建型负载爆炸） | 仅老对象覆写/删除记录（初始化短路） |

**吸收的工程件**（路线无关）：gcwb buffer/队列/空闲池/锁禁嵌套模型与故障注入、
force_full 回退协议、gc_ready/gc_fini_fast（含 quiesce）启动/退出窗口、三条恢复路径 HB 证明、
分配-初始化-发布协议与无 P 线程限制、span 所有权无 safepoint、写点存储事实
审计（§4.2–4.4）、issue 158 帧残留修复、JIT helper 协议、测试组织手法。
**不合入分支代码**：屏障语义相反，测试断言按 SATB 重写。

## 14. 开放项（实施前需拍板或实施中测量决定）

1. **环境变量命名**：本文档用 `KOALA_GC_MODE=stw|cms`（讨论定稿）；分支已落地
   `KOALA_GC=full|cms`。是否对齐分支命名以免两套变量，实施步骤 0 前确认。
2. **dict 旧存储 GC 块化（已决，§8.5；6.1 已落地并实测，v4.16）**：v4.2 改向首选
   GC 块化（标记期不 free，换块 shade 旧块），延迟释放链表降为兜底；entries 为
   **可扫描块 `dict_entries_type`**（C1，非字节叶子）。计数口径已测
   （`test/test-bench/gc/results-6.1.md`）：entries 块 = 48（GCLarge 头）+ 24
   （DictEntries 头）+ 40·cap 字节计入 GC 堆（cap32→1352、cap64→2632、
   cap256→10312，三处实测吻合），indices（4·size）仍 malloc 不计；2000 个
   24 entry 的 int→int dict 微基准：normal 块 2035→4039（+1 块/dict）、
   used 432.4KB→3.1MB；空 dict 仍零 entries（首次插入才分配）。dict 密集负载
   触发次数因此上升：512K 小堆下回归负载须按「小 dict + 显式 gc.collect」组织，
   原 100 worker × 150 entry 形状峰值 >600KB 会 OOM panic（cms/stw 皆然，
   非屏障缺陷）。第 7 项（hashset）已于 6.2 落地。
3. **release VERIFY 策略（已决，v4.10；5.4 已回填，v4.15）**：release 完全编译剔除，
   验证设施不进正式版本（2026-12-22）；无运行时开关。VERIFY 成本仅在 debug 下测量
   供参考：callgrind `gc_verify_marked` inclusive 占全程序指令 3.70%（≈0.28ms/周期
   @10K live，约 debug stw2 均值 1/3），release nm 0 符号复核（§11.2.2）。
4. **启动期极小 max 隐患**（`KOALA_THREADS=4 KOALA_GC_MAX=1`）：独立复现、
   独立 issue，不混入 CMS 步骤。
5. **JIT helper 成本（5.4 已回填，v4.15）**：默认 stw 模式 SET_FIELD 多一次 helper
   调用的开销由步骤 5 基准量化：callgrind 21.0 Ir/写 ≈1.96ns/写（field_write 单写
   成本主体），cms 活跃屏障仅 +0.7–2.4%，jit0 对照 5.19ns/写（§11.2.2）；内联开关
   检查 / stw 直存快路径是后续优化。
6. **备选屏障路线（已决，§16）**：选 SATB（v4.3），不选 card marking；card 的
   栈成本随运行 G 数增长违背 §1 硬标准。改推 card 的实测触发条件见 §16。
7. **容器改造的行为变化（E2；6.3/6.4 已落地并实测，v4.18）**：collections 计数
   口径已测（`test/test-bench/gc/results-6.3.md`、`results-6.4.md`）：VALUES 块
   = **16 槽头 + 16·cap** 字节计入 GC 堆，容量 8→16→32 倍增，24 元素 ⇒ cap32
   ⇒ **528 B/容器**（Stack/Queue/Deque 三者小样本实测一致，2000 容器大样本交叉
   验证吻合）；LinkedList 节点 = 16 + 48 = **64 B/节点**，**每元素一个 GC 块**，
   24 元素/表 ⇒ 1536 B，为连续存储容器的 **2.9 倍**（2000 表 ×24：normal
   2033→50033、used 360.0KB→3.3MB）。空容器零存储（首次 push 才分配），口径不变。
   改造前这些存储是 malloc，**完全不进触发计数**；改造后容器密集负载的触发次数
   与堆占用同步上升，且换块/摘链瞬间旧块并存至本轮 sweep。**口径注意**：
   `gc.get_count()` 的 normal = `nr_normal`（上次 sweep 后存活）+ 已结算的
   `gc.count`，小块分配先记 `mc->local_count`、只在 `gc_refill` 结算
   （gc_cms.c:397），故**读数前必须 `gc.collect()`**，否则是分批结算的下界。
   LinkedList 若将来要降节点成本，方向是**节点池/块内连续分配**（后续优化，
   非本步范围）。**hashset（6.2）已落地**：原「遍历顺序是否属语义承诺」的悬置项
   经实测消解——旧 `HashMap` 本就带 `ord_list`（ordered list）**保插入序**，
   新旧实现在「100 元素乱序插入 + 删 1/3 + 重插 50」下遍历序列**逐字一致**，
   故**无可观测行为变化**；`hashset.kl` 原 doc 写「unspecified」只是未据实描述，
   本次改为插入序属**文档纠正**而非契约收紧。存储粒度沿用 dict 的
   `dict_entries_type` 整块（value 槽恒 `no_value`）。计数口径与触发次数见
   `test/test-bench/gc/results-6.2.md`。
8. **S1 等待上限与快照位图停顿（B3/E1，5.4 已回填，v4.15）**：S1「挂起栈扫完」等待
   上限取 `GC_S1_WAIT_MS 50.0` 维持（实测 scan 峰值 release 4.609ms / debug 7.638ms，
   ≥6.5× 余量未触顶）；快照位图开启后 debug STW-1 均值 +0.3–0.5ms、峰值 2–3.4ms
   （量级 10⁻¹ms 均值，§11.2.2；不入生产基准，B2）。

## 15. 写屏障算法谱系与备选路线（讨论记录）

> 本节是选型论证记录；选型已定 SATB（§16），本节保留权衡过程供回溯。

### 15.1 算法谱系

写屏障的本质是维护三色不变式，分两大流派 + 几条特殊路线。根本分野：
**插入系（Dijkstra/card）保「Remark 时刻可达」，删除系（SATB）保「快照时刻可达」**，
这决定根处理方式与浮动垃圾量。

| 家族 | 算法 | 屏障动作 | 代表 | 根处理 |
|---|---|---|---|---|
| 插入（增量更新） | Dijkstra '78 | shade **新值** | Go 1.7、Java CMS | Remark 重扫根/栈 |
| 删除（SATB） | Yuasa '90 | shade **旧值** | Java G1、**v4** | 快照一次，不重扫 |
| 混合 | Go 1.8 hybrid | 堆写 shade 旧+新，栈并发一次性扫 | Go 1.8+ | 不重扫栈 |
| 条件 | Steele '75 | 黑源插白 → 源退灰或 shade 新 | 学术 | 需重扫，非单调 |
| 读屏障 | Baker treadmill | 读到白 → shade/转发 | 实时复制 GC | 每次读付费 |
| 加载屏障+染色指针 | ZGC / Shenandoah / C4 | 读时校验颜色位、自愈 | 并发**压缩** GC | 指针格式改造 |
| 粗粒度脏跟踪 | Card marking | 写 → 脏一字节（卡表） | Java CMS、G1 RS | Remark 重扫脏卡 |
| 页级脏跟踪 | mprotect / userfaultfd / soft-dirty | 写保护页 → 缺页记录 | Boehm、ART CC | 缺页成本高 |

### 15.2 对 koala 值得比的三个竞争者

**Go 混合屏障**（已核对 proposal 17503）：堆写同时 shade 旧值（Yuasa，恒做）
+ shade 新值（Dijkstra；proposal 逻辑上「仅还有灰栈时需要」，Go 实现为简化恒
shade 新值）；栈不打屏障，并发期异步一次性扫完，Remark 不重扫，靠「修改版强
不变式 + 灰保护路径」证明。
对 koala 劣势：每次堆写都 shade 旧值（构建型负载流量高于 v4，无扫描单元已黑过滤与
nil 短路），用更高每写成本换栈机制简单；v4 已用惰性栈解决栈问题，不必再背
插入流量。**不更好。**

**Card marking（Java CMS 原型，最强竞争者）**：堆按 512B 分卡，屏障 =
`card_table[addr>>9] = DIRTY` 一条字节存储；Remark 重扫脏卡 + 重扫**本周期运行过
的所有 G 栈**。

- 屏障极简：无 buffer、无容量慢路径、**无 force_full 整套子系统**（卡表预分配
  定长永不耗尽）——v4 吸收的 force_full 回退协议可整体删除。
- 审计极简：任何引用写（含 memmove/memcpy）脏目标卡即自动覆盖，**不需要 §10
  逐操作「shade 旧值/搬移区间/删除区间」语义**——v4 最大风险面（审计完备性）
  被消解；**搬移漏标（§3.5 问题）由 Remark 重扫脏卡天然修复**，并发扫描期无需
  逐操作 shade。但 malloc 存储不在卡表覆盖内，写这类内存须转标脏宿主对象的卡。
- 代价：① 属插入系，Remark 重扫脏卡（512B=32 槽，比 v4「只扫被 shade 旧值」粗，
  但仍变更量级、与堆无关，达标）；② **栈成本是「本周期运行过的 G 数」而非 O(P)**
  ——插入系下栈写无屏障，凡本周期运行过的 G 栈都可能持白对象须重扫（这正是
  Go 1.7 栈重扫停顿长的根因），削弱了 card 相对 v4 惰性栈的优势；③ 脏卡重扫需
  按对象边界迭代（小 span 槽宽固定易办，大对象需块边界）；④ 卡表内存 ≈ 堆 0.2%。
- 浮动垃圾反而比 SATB 少（插入系回收快照后死亡对象）。

**脏对象链表 + DIRTY 标志（折中）**：屏障 =
`if (marking && !(src->flags & DIRTY)) { src->flags |= DIRTY; push(src); }`，
Remark 用 `_mark` 重扫脏对象。比 card 精确（对象粒度，无卡迭代，复用 `_mark`）；
比 v4 简单（无旧值提取、无宿主颜色读、无逐操作语义，写即脏源，DIRTY 位天然去重）；
仍保留 buffer + force_full（不如 card 处）；本质「对象粒度 Java CMS」，正确性
故事比 SATB 直白（新对象被写即脏、Remark 补扫，不依赖定理）。栈成本同 card：
Remark 须重扫本周期运行过的 G 栈（插入系，非 O(P)）。

### 15.3 选型评估

| 维度 | v4（SATB+buffer） | Card marking | 脏对象+DIRTY |
|---|---|---|---|
| 屏障每写成本 | **最低**（过滤旧值+扫描单元已黑） | 低（字节存储） | 中（标志测试+偶发 push） |
| 审计复杂度/风险 | 高（逐操作 shade，§8.5 原语化后收敛） | **最低**（写即脏卡） | 低（写即脏源） |
| 运行时子系统 | buffer+force_full+颜色原子读 | **仅卡表，无 force_full** | buffer+force_full+DIRTY |
| Remark 工作量 | **最小** | 较大（脏卡粗扫） | 中（脏对象） |
| 浮动垃圾 | 较多 | **较少** | 较少 |
| 栈 | 不重扫 | 重扫本周期运行过的 G 栈 | 重扫本周期运行过的 G 栈 |
| 工业验证 | G1 | **Java CMS 20 年** | CMS 变体 |

结论：**要极致屏障吞吐 + 最短 Remark + 栈不重扫 → v4 最优**，代价是审计风险
（VERIFY + 压力测试兜底）；**要实现简单 + 审计稳健 + 砍掉 force_full → card
marking 更优**，它把 v4 最吓人的「全写点精确审计」降级为「写就脏卡」、并天然
修复搬移漏标，Remark 仍达标，是 Java CMS 跑了二十年的成熟形态。**但 card 的栈
成本随本周期运行 G 数增长（非 O(P)），v4 惰性栈在「大量短命 G」负载下停顿更优**
——这是选型的关键权衡。脏对象+DIRTY 是两者间安全折中。

建议（历史记录）：v4 为性能优先方案；card marking 曾被视为落地稳健的备选。
**最终选型已定 SATB，见 §16**；本节保留权衡过程，改推 card 的实测条件见 §16。

## 16. 选型结论：SATB（v4.6 定稿）

**结论：采用 SATB（v4.3），不选 card marking。** 理由按重要性排序：

1. **硬标准决定选型**：§1 要求「停顿与挂起协程数无关」。card 属插入系，Remark
   必须重扫本周期运行过的所有 G 栈，koala 协程密集，此项无上界（Go 1.7 栈重扫
   停顿长的根因）。SATB + 惰性栈在结构上满足该标准，card 不满足。
2. **card 的两大优势被 §8.5 改造抵消大半**：存储 GC 块化后 SATB 写点收敛到
   §8.5 原语 + 扫描单元规则（C3），审计面从「每容器每操作」缩到「几个原语 +
   调用规范」；force_full 子系统分支已实现可直接吸收。
3. **card 在 koala 并不省事**：每写标脏卡；dict entries/节点等非连续存储需转标
   宿主卡；Remark 扫脏卡需对象边界。

**吸收 card 长处降低 SATB 风险**：debug 快照位图校验（§11.3）直接验证 SATB
不变式「快照可达 ⇒ 必被标记」，比影子卡表更强，release 零成本。

**改推 card 的条件**（实测触发才重议）：典型负载下每周期运行 G 数很少，且
SATB 原语化后屏障漏点仍频繁。届时重开 §14.6。

---

*本文档由方案讨论定稿整理（v4.6，含六轮 review 修订与选型结论）。实施须经明确
批准；实施进度与问题记录走 `issues/` 流程，不在本文档维护待办。*

