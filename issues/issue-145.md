# 145. 槽位调用去虚化 / 单态内联缓存（长期性能）

← 返回 [问题列表](issues.summary.md)

- [ ] 运行时单态 IC 已实现并实测 ~1.0×（callgrind −5.76% / −2.9% Ir）后回退；primitive 快路径与 A' 内建快路径亦均回退；剩余瓶颈为 helper 调用开销，编译期去虚化受泛型类型擦除所限
- [x] 修订瓶颈分析（inclusive Ir）：`map_ops` 大头是 int-key hash 走完整槽位分发（23%）+ 逐 entry malloc（13%）+ 退出释放（16%）；`alloc_obj` 是逐对象 calloc（35%）+ 退出释放（17%）
- [x] fast-exit 已实现并合入工作树：仅 `--fast-exit` 开关（`KOALA_FAST_EXIT=1/0` 可配），**所有构建默认关闭**；开启时实测 `alloc_obj` **1.144×**、`map_ops` 1.027–1.071×
- [x] 墙钟落地重归因（分阶段 hyperfine + callgrind cache/branch 模拟）：`alloc_list` 计算/吞吐型（分发单态预测完美）、`alloc_obj` 分配+GC 访存延迟型、`map_ops` 链式 hashmap 访存 + megamorphic `kl_call_cfunc` 分发误预测；Ir 占比≠墙钟，详见「墙钟落地归因」
- [x] STW 修正（2026-12-09）：「GC 标记并行、不占主线程墙钟」**有误**——`gc_do_collect` 全 STW，实测 alloc_obj 停顿 42–49 ms（~25% 墙钟）、alloc_list ~6 ms；GC 停顿削减应排到分配池之前，详见「STW 修正」
- [x] 候选 (a) dictmap 已实现（dict 专用紧凑开放寻址表，hashset 未动）：配对 A/B `map_fill` **1.99×**（212.3→106.7 ms，≈Go 100.2 ms）、`map_ops` **1.83×**（368.2→201.0 ms，Go 136.2 ms 的 1.48×）；全量回归 + 强制 JIT + ASan 通过；review 后修复缩容抖动 / equal 重入失效槽位 / 迭代器越界（测试 10→14 例，新增 `map_del` 基准，178 ms 快于 Go 207 ms）
- [ ] 按收益/风险排序待做：int-key 内联 hash（低风险，墙钟估 ~10–15%）> alloc_obj 分级池/bump 分配（最大潜在，高风险，见 issue-149）> hashset 迁移 dictmap；alloc_list 仅编译期去虚化可行时投入

---

### 详细描述

<details>
<summary><b>📌 背景与现状</b></summary>

- `test/test-bench/test_num.kl` 的注释指出：泛型数值循环的瓶颈是运行时槽位分发
  `kl_call_slot`，解释器与 JIT 都要付；JIT 只省了字节码 fetch/decode，大幅提速需
  去虚化 / inline cache（Yowie/Bunyip）。
- **当前 HEAD 为基线**：本轮试过的三条快路径（primitive 数值快路径、A' 内建
  list/dict 直调、运行时单态 IC）均已回退，源码与 HEAD 一致。
- 槽位分发链：JIT 发射 `kl_jit_slot3`（拷贝 `args[3]` + `__ks()` + 写 `cf->pc`）→
  `kl_call_slot`（`kl_typeof` → `tp->slots[slotid]` → `stack_top` 预留/恢复）→
  `kl_call_cfunc`（owner / static / not_impl 判定后调 `func`）。**该链编译进 `koala`
  可执行文件**（eval.c / jit.c），list/dict native 在 `libkoala.so`。
- callgrind self-Ir 占比（release，JIT=1，基线）：`alloc_list` 分发 ≈43.7%
  （`kl_call_slot` 15.09% + `kl_jit_slot3` 13.72% + `kl_call_cfunc` 12.62% +
  `kl_typeof` 2.19%），`_list_getitem` 仅 5.76%；`map_ops` 分发 ≈29%；
  `alloc_obj` malloc/GC ≈50%+，分发 ~13%。

</details>

<details>
<summary><b>🎯 目标</b></summary>

- 在槽位调用点引入**单态内联缓存**：缓存上次命中的 `TypeObject*` 与目标 `Object*`
  （cfunc 函数指针或 CodeObject），接收者类型不变时直接调用，跳过分发。
- 多态 / 类型变化时回退到现有 `kl_call_slot` 全路径，语义不变。
- 与 JIT 协同：JIT 可在编译期对单态调用点去虚化，直接发射目标调用。

</details>

<details>
<summary><b>📊 三轮实验与测量结论（2026-12-08，均已回退）</b></summary>

- **primitive 数值快路径**（`slotcalls.h` 的 `kl_num_fast_arith` / `kl_num_fast_cmp`）：
  覆盖内建 int/uint/float 泛型算术/比较，收益不足，已回退。
- **A' 内建 list/dict 直调**（导出 `kl_list_getitem/setitem`、`kl_dict_getitem/setitem`，
  `eval.c` 加 `jit_fast_subscript`，`is_ref` + 精确 `IS_LIST`/`IS_DICT` 守卫）：
  配对 A/B（12 轮中位数减 noop）JIT=1 `alloc_list` 62.9→53.3 ms（**1.18×**）、
  `map_ops` 388.8→314.9 ms（**1.235×**）、`alloc_obj` 噪声；JIT=0 ~1.0×。
  用户判定收益偏小，已回退。
- **运行时单态 IC**（本轮）：`JitEntry` 挂 per-pc `SlotIC{tp,fn}`（按 `num_insns`
  分配，`pc - start_pc` 索引），`kl_jit_slot3`/`get_item_imm`/`set_item_imm` 命中复用
  `fn` 并内联 cfunc 分发（`jit_invoke_slot`），miss 解析 `tp->slots[slot]` 回填。
  槽位一次性安装（`kl_tp_add_method` 断言原值 NULL），类型指针即有效失效键。
  - 正确性：`./test-debug.sh` **691/691 lit + 13/13 C 全过**；强制 JIT
    （`KOALA_JIT_THRESHOLD=1`）负索引/越界 panic/缺键 panic/str-key dict/用户类
    `__getitem__`/`__setitem__`（CODE 分支）JIT=0/1 逐字节一致。
  - 配对 A/B（12 轮中位数）JIT=1：`alloc_list` **1.024×**、`alloc_obj` 0.982×、
    `map_ops` 0.988×（≈噪声）。
  - callgrind 总 Ir：`alloc_list` 728.9M→686.9M（**−5.76%**）、`map_ops`
    1445M→1403M（**−2.9%**）。`kl_call_slot` 110M→0、`kl_call_cfunc` 92M→46M，
    但 `kl_jit_slot3` 100M→**220M（占 alloc_list 32%）**——省下的槽表查找/调用开销
    被 IC 查找 + 不可约的 marshalling 抵消。
  - **结论**：运行时缓存槽目标的收益上限被 helper 调用开销（`args[3]` 拷贝 +
    `__ks()` + 写 `cf->pc` + `stack_top` 预留/恢复 + `kl_typeof`）卡死，~1.0× 低于
    门槛，已回退。`map_ops` 大量分发走方法调用路径（`kl_jit_call_helper`）与 int-key
    hash，不在 slot3 路径，故仅 −2.9%；`alloc_obj` 为 GC/malloc 主导，分发优化无感。

</details>

<details>
<summary><b>🔍 修订瓶颈分析（2026-12-08，inclusive Ir，基线 release JIT=1）</b></summary>

此前只看 self-Ir 且未区分退出释放 / GC 线程，归因有误。按**含子调用累计指令**重看：

- **map_ops（总 1445M）**：外层 `kl_jit_slot3` 累计 79%，其中——
  - **int key 求 hash 走完整槽位分发**（`kl_call_slot'2` → `kl_call_cfunc'2` →
    `_int_hash` → `mem_hash`）**336M（23%）**，每次约 168 条指令；
    `_dict_entry_eq_` 已有 int 快路径，hash 侧没有。
  - 逐 `DictEntry` malloc **184M（13%）**。
  - **退出释放**（`hashmap_fini` → `_dict_entry_free_` → free）**233M（16%）**。
  - hashmap put/rehash/get 约 245M（17%）。
- **alloc_obj（总 1377M）**：`kl_jit_new` → `gc_alloc` → calloc **485M（35%）**；
  GC 标记线程 277M（20%，并行线程，墙钟影响另测）；**退出释放 235M（17%）**；
  分发 + append 约 20%。
- **alloc_list（总 729M）**：下标分发 45% + append 方法调用 29%，但 A' 去掉
  ~288M Ir 墙钟仅 1.18×——指令便宜，墙钟另有 memcpy/缺页/启动成分，需分阶段
  墙钟测量后再决定是否继续投入。
- **Ir ≠ 墙钟**：free/malloc 每条指令便宜但量大；GC 线程 Ir 不占主线程墙钟；
  退出释放在主线程、**计入墙钟**（Go main 返回直接 exit，不付这笔）。

</details>

<details>
<summary><b>🧱 墙钟落地归因（2026-12-08，分阶段 hyperfine + callgrind cache/branch 模拟）</b></summary>

inclusive Ir 仍不等于墙钟。本轮把每个 bench 拆成单阶段，与 Go 等价程序逐阶段对比，
并用 `callgrind --cache-sim=yes --branch-sim=yes` 拿 cache 缺失 / 分支误预测（perf 被
`perf_event_paranoid=4` 禁用，用模拟替代）。CPU：Core Ultra 7 155H，L2 18MiB / L3 24MiB。

**分阶段墙钟**（release JIT=1，hyperfine 12 轮均值减 noop；Koala noop 4.7ms、Go noop 1.2ms；
「差」= 完整 bench 净时 − 对应 fill 阶段净时）：

| 阶段 | 操作数 | Koala 净 ms | Go 净 ms | K/G | Koala ns/op |
|---|---:|---:|---:|---:|---:|
| loop_only（空循环） | 2M | 2.1 | 1.0 | 2.1× | 1.05 |
| list_fill（append） | 2M | 44.0 | 23.6 | 1.86× | 22 |
| alloc_list 下标（差） | 2M | 21.3 | 3.7 | 5.8× | 10.7 |
| obj_fill（构造+append） | 1M | 140.5 | 64.7 | 2.17× | 140 |
| obj_noretain（构造不保留） | 1M | 83.6 | 0.6 | ~139× | 84 |
| alloc_obj 下标（差） | 1M | 11.0 | ~0 | — | 11 |
| map_fill（插入） | 1M | 200.9 | 99.0 | 2.03× | 201 |
| map_ops 查找（差） | 1M | 146.4 | 36.0 | 4.07× | 146 |

**cache / branch 模拟**（release JIT=1；总 Ir 含 GC 线程，full-exit 单线程口径另注）：

| bench | 总 Ir | LL 缺失 | 间接分支误预测 Bim | 瓶颈类型 |
|---|---:|---:|---:|---|
| alloc_list | 745M | 2.2M | 40K（0.4%） | 计算/吞吐型 |
| alloc_obj | 1148M | 7.2M | 40K（0.2%） | 访存延迟型（分配+GC） |
| map_ops | 1229M | 5.4M | **6.04M（31.3%）** | 访存延迟 + 分发误预测 |

**逐函数归因要点**：

- **map_ops**：LL 读缺失 **88%** 在 `hashmap_get`(32%) + `rehash`(33%) +
  `_dict_set_item`(18%) + `_dict_get_item`(6%)——链式「桶数组 → 独立 malloc 的
  DictEntry」指针追逐 + 扩容 rehash（1M entry×72B≈72MB + 2M 桶×8B≈16MB，远超 L3）。
  间接误预测 **83%** 在 `kl_call_cfunc`(66%，**该调用点 100% 误预测**) +
  `_dict_set_item`(17%)：同一 native 调用点被 hash / setitem / getitem 轮流命中
  （megamorphic）。int-key 求 hash 全链 ~35% Ir（`kl_call_slot` 15% + `kl_jit_slot3`
  7.4% + `mem_hash` 8% + `_int_hash` 2.5% + `kl_typeof` 2.3%）；`_int_hash` =
  `mem_hash(&ival, 8)` 的 FNV-1a 逐字节循环。
- **alloc_obj**：LL 读缺失 ~52% 在 GC 标记（`gc_thread_main` 23% + `gc_mark_value`
  30%，**并行线程**，不直接占主线程墙钟，仅争带宽/缓存）、23% 退出 free、16% JIT
  循环；LL 写缺失 **44% 在 `_int_malloc`**。主线程分配链 `gc_alloc_block` → calloc →
  `_int_malloc` ~22% Ir。分发 Bim≈0（单态）→ **分发不是瓶颈**。
- **alloc_list**：分发 ~57% Ir 但 **Bim≈0**——两个独立单态循环（先 2M append 再 2M
  getitem），`kl_call_cfunc` 每个循环只调一个目标，BTB 预测完美。LL 写缺失 47%
  `_list_append` + 50% memcpy（扩容）；LL 读缺失 43% `_list_getitem` + 45%
  `gc_mark_value`，但总量仅 2.2M，连续数组预取掩盖延迟 → IPC~2.3 计算型。

**修正结论**：

1. **alloc_list 计算/吞吐型**：分发指令多但预测完美，省 Ir≠省时间（解释 A' −288M Ir
   仅 1.18×）。append 阶段（44ms，67%）> 下标（21ms，33%）。提速须**减少分发指令数**
   （编译期去虚化/内联），而非改预测；扩容 memcpy/缺页是 append 写侧成本。
2. **alloc_obj 访存延迟型**：主线程瓶颈是逐对象 `gc_alloc_block`→calloc→`_int_malloc`；
   GC 标记并行。方向：**分级池 / bump 分配**，不是分发。
3. **map_ops 访存 + 分发误预测双重**：88% LL 缺失在链式 hashmap（**结构问题**），
   6M 间接误预测来自 megamorphic `kl_call_cfunc`。方向：**开放寻址 + 内联 entry**
   （治本，攻 88% LL 缺失）> int-key 内联 hash（治标，攻误预测 + 35% Ir）。

**为何此前运行时 IC ~1.0×（现已解释）**：alloc_list 分发已预测完美（无可省）；
map_ops 的 megamorphism 发生在**单个 native 调用点内由不同 slot**（hash vs getitem）
造成，per-pc 按接收者类型的 IC 键无法区分（接收者同为 dict），故无效。

**profiling 注意**：`callgrind --separate-threads=yes` 会使 `.out` dump 为空（0 字节），
与 fast-exit 无关；改用 full-exit（`KOALA_FAST_EXIT=0`）且不带 `--separate-threads`
即可正常 dump 逐函数数据。

</details>

<details>
<summary><b>📌 STW 修正（2026-12-09，实测推翻「GC 并行」假设）</b></summary>

上方「墙钟落地归因」中「GC 标记并行线程，不直接占主线程墙钟，仅争带宽/缓存」**有误**：

- **代码事实**：`gc_thread_main` = `gc_stop_world` → `gc_wait_stopped(全部 P)` → `gc_do_collect` → `gc_start_world`；`gc_do_collect` 注释 "One collection, on the GC thread while every mutator is stopped"。标记+清扫**全 STW**，停顿在主线程关键路径上（触发回收的 mutator 在 `gc_collect` 里等 `done_cond`）。
- **实测**（原版库 release，`KOALA_GC_DEBUG=stats`，3 轮）：alloc_obj 5 次回收 3.7/5.8/7.8/11.2/20.2 ms，合计 **42–49 ms ≈ 181 ms 墙钟的 23–27%**；trigger=alive×2，停顿随存活集增长。alloc_list 5 次合计 **~6.3 ms ≈ 10%**。
- **alloc_obj 归因修正**：最大单项是 GC STW（~25%），其次退出释放（~17%，fast-exit 已解），两项合计约对 Go 差距（112 ms）的 2/3；逐对象分配链（calloc+锁+登记+冷写）是剩余 ~30–40 ms。issue-149 首次重估的「四块分散、无单一杠杆」不成立；其「分发 14.6% 是杠杆」也不成立（单态 Bim≈0，IC 实测 ~1.0×）。
- **候选排序影响**：GC 停顿削减应排在 (d) 分配池之前。低风险第一步：**无指针类型标记跳过**——`instance_mark`（typeobj.c）无条件遍历全部字段调 `gc_mark_value`，`Point{x,y int}` 无引用字段仍付全额扫描；Go 按类型元数据跳过 pointer-free span。结构性解法：并发/增量标记（设计文档提及 CMS 备而不用，在 M:N 运行时启用是大工程）。
- **alloc_list 结论维持、措辞修正**：单态吞吐型（Bim≈0），非 megamorphic（那是 map_ops）；GC 占 ~10%，小但非零；省 Ir ≠ 省墙钟（A' −288M Ir 仅 1.18×）。

</details>

<details>
<summary><b>🧭 测量方法教训</b></summary>

- **JIT 分发链编译进 `koala` 可执行文件**（eval.c / jit.c），list/dict native 在
  `libkoala.so`。**只换 `.so` 测不到 JIT 侧改动**——必须 binary + lib **成对替换**。
  早期「无收益」误判即源于只 swap `.so`。
- 正确做法见 `/tmp/ab2_timing.sh`：`run_ns` 用 `$KA/bin/koala` 配 `$KA/lib`，
  基线 `/tmp/koala_base/build/release`（HEAD）配其自身 lib；12 轮取中位数并减 noop
  启动开销，JIT=0/1 各测一遍。
- callgrind（`/tmp/cg.sh` 模式，release + JIT=1）量化 self-Ir 占比，定位真正热点；
  墙钟加速比与 Ir 降幅不等价（IPC / cache / GC 影响），两者须并看。
- 任何后续基准声明都必须：配对 binary+lib A/B + 全量回归 + 强制 JIT 边界测试。

</details>

---

### 修复方案

<details>
<summary><b>🛠 候选方案（待讨论）</b></summary>

- [x] 调用点侧缓存：per-pc `SlotIC{tp,fn}` 已实现并实测 ~1.0×（−5.76% / −2.9% Ir），收益不足回退
- [x] 类型侧版本戳：证实**不需要**——槽位一次性安装（`kl_tp_add_method` 断言原值 NULL），类型指针即有效失效键
- [ ] JIT 编译期去虚化：受泛型类型擦除所限（无 `list[int]` 特化、无 `TP_FLAGS_FINAL`），需精确类型运行时守卫，难以编译期定靶
- [x] 基准验证：配对 binary+lib A/B + callgrind self-Ir，结论见「三轮实验与测量结论」

</details>

<details>
<summary><b>📋 按墙钟收益/风险排序的候选（2026-12-08，待讨论授权）</b></summary>

依据「墙钟落地归因」，Ir 占比不再作为排序依据，改按**该阶段墙钟占比 × 与 Go 的倍数差**：

- [x] **(a) map_ops 开放寻址 + 内联 entry**（已实现为 dictmap，2026-12-08，见下方「已实施：dictmap」）：
  攻 88% LL 缺失（链式桶→独立 malloc entry 指针追逐 + rehash）。稀疏索引表 +
  稠密内联 entry（CPython compact dict 布局），插入序由稠密数组天然保证。
  实测 `map_fill` **1.99×**、`map_ops` **1.83×**。hashset 仍用链式 hashmap，待迁移。
- [ ] **(b) int-key 内联 hash**（**低风险**，墙钟估 ~10–15%）：在 dict 调用点 /
  `kl_call_hash` 对 int/uint/bool/float 直接算 hash，绕过 `kl_call_slot` →
  `kl_call_cfunc`（megamorphic 误预测源）→ `_int_hash` → `mem_hash` 链（~35% Ir）。
  镜像 `_dict_entry_eq_` 已有快路径。hash 值须与 `mem_hash(&ival,8)` FNV-1a 一致
  （或改更快 hash——迭代序由 `ord_list` 保证，不受 hash 值影响）。主要收益是消除
  分发误预测（~6M Bim 中的 hash 份额）+ 部分 Ir，**非** 88% LL 缺失，故收益有限。
- [ ] **(c) DictEntry slab/arena**（中风险，~−13% Ir + 减 malloc LL 写缺失）：
  逐 entry `malloc` 改批量分配，降低 `_int_malloc` 写缺失与分配指令。与 (a) 部分重叠。
- [ ] **(d) alloc_obj 分级池 / bump 分配**（最大潜在，**高风险**）：替换逐对象
  `gc_alloc_block`→calloc→`_int_malloc`（主线程 ~22% Ir + 44% LL 写缺失）。
  按大小分级、指针递增分配、免清零已清零 span，对标 Go mcache。GC 扫描/safepoint
  契约复杂，风险高。
- [ ] **(e) alloc_list**：分发已预测完美，运行时优化无空间；仅**编译期去虚化/内联**
  可行时投入（受泛型类型擦除所限）。append 扩容策略（预分配/增长因子）可小幅减少
  memcpy/缺页，收益有限。

**建议落地顺序**：先 (b)（低风险验证流程）→ 评估 (a)/(c)（map_ops 治本）→ (d)（alloc_obj）。
每步：配对 binary+lib A/B + 全量回归（debug / `KOALA_FAST_EXIT=1` / release / ASan 忽略
issue-147 两失败）+ 强制 JIT 边界逐字节一致。

</details>

<details>
<summary><b>✅ 已实施：fast-exit（退出跳过逐对象释放，2026-12-08）</b></summary>

- **机制**：`koala_finalize` 照常执行 JIT 统计、静态类型清理、停工作线程、
  `kl_procs_abandon`；fast 分支调新拆出的 `gc_stop()`（停 GC 线程 + safepoint，
  保留堆），跳过 `gc_fini` 的 `gc_free_list`（含 `dict_free` 等 `_free` 钩子）
  及模块表 / atom 表等纯内存清理，`main` 正常返回由 libc `exit()` flush C stdio。
- **开关**（优先级 CLI > env，默认全 0）：仅 `--fast-exit`（`++` 前后均可）；
  `KOALA_FAST_EXIT=1/0`。2026-12-08 修订：移除 `--no-fast-exit` 与 CMake
  `KOALA_FAST_EXIT_DEFAULT`（release/pgo 不再默认开启），帮助文本不再列
  KOALA_FAST_EXIT 说明。
- **改动文件**：`include/args.h`、`src/runtime/args.c`（普通 0/1 `fast_exit`，
  CLI 只能开启故无需三态）、
  `src/runtime/vm.c`、`src/runtime/gc.c`、`include/runtime/gc.h`、`CMakeLists.txt`。
- **安全性依据**：逐一核对所有 `_free` 钩子——纯内存释放（OS 回收）、关 fd
  （内核退出时关闭）、`process_free` 仅回收僵尸（孤儿由 init 接管）；**无钩子
  负责 flush**。`sys.exit` 本就直接 libc `exit()`，不受影响。
- **验证**：debug 691/691 lit + 13/13 C；`KOALA_FAST_EXIT=1` 的 debug 同样全过；
  release（当时默认开，现已改为默认关）691/691 + 13/13；ASan 两个失败为 HEAD 既有（见 issue-147）。
  边界：print 输出 / 退出码 / `sys.exit(3)` / 写文件不 close / 孤儿子进程 /
  `--test` 模式，fast 与 full 输出逐字节一致。
- **实测**（配对 binary+lib，12 轮中位数减 noop）：JIT=1 `alloc_obj`
  180.3→157.6 ms（**1.144×**）、`map_ops` 1.027×、`alloc_list` ~1.0×；
  JIT=0 `alloc_obj` 1.142×、`map_ops` 1.071×。callgrind：`koala_finalize`
  235M→**264K Ir**；总 Ir `alloc_obj` −17.1%、`map_ops` −16.2%。
- **关联**：`sys.stdout`/`stderr` BufWriter 退出不 flush 是既有问题（issue-146），
  fast/full 两路径同样丢失，与本改动无关。

</details>

<details>
<summary><b>✅ 已实施：dictmap（dict 紧凑开放寻址表，2026-12-08）</b></summary>

- **设计**（CPython compact dict 布局）：稀疏 `int32_t indices[]`（`-1` 空、
  `-2` tombstone）+ 稠密 append-only `DictMapEntry{uint64 hash; TValue key, value}`。
  删除只标 tombstone + 稠密槽 `hash = UINT64_MAX`（`kl_call_hash` 为 32 位，不冲突）；
  探测 `i = (5*i + perturb + 1) & mask; perturb >>= 5`。插入序由稠密数组天然保证，
  迭代器存稠密下标（realloc 安全）。最小表 8，首次插入才分配；`grow_at = size*2/3`，
  resize 重建索引并压实 tombstone（键唯一，无 equal 回调 ⇒ 无用户代码/GC/重入）；
  `count*4 < size` 且更小表确实放得下才缩容（见下方 review 修复），稠密容量
  过半闲置时减半。内存走 `malloc/realloc` 包装（`dictmap_alloc/dictmap_realloc`，
  对象私有数据，GC 不追踪），`dict_free` 调 `dictmap_fini`。
- **改动文件**：新增 `include/runtime/dictmap.h`、`src/objects/dictmap.c`
  （注册进 `src/CMakeLists.txt`）；`include/runtime/dictobj.h`（`HashMap map` →
  `DictMap map`）；`src/objects/dictobj.c` 全量迁移（删除 `DictEntry`/逐 entry
  malloc/free，`_dict_entry_eq_` → `_dict_key_eq_`，mark/foreach 直扫稠密数组）。
  通用链式 `common/hashmap.c` 保留给其他使用者；**hashset 未动**。
- **验证**：debug 692/692 lit + 13/13 C；`KOALA_FAST_EXIT=1` 与 `KOALA_JIT=1`
  全量各 692/692；release 691/691 + 13/13（新测试加入前）；ASan lit 691/692、
  C 测试仅 `c_fiber` 失败——均为 issue-147 既有问题，dict 相关全过且
  `detect_leaks=1` 无泄漏。新增 `test/test-ut/test_ut_dict_compact.kl` 10 例
  （多次 resize 后顺序、覆写保位、删除+重插移尾、200 轮 tombstone churn、
  5000→100 缩容再增长、常量 hash 碰撞链、clear 复用、churn 后反向/步长迭代、
  合并顺序），解释器/强制 JIT/release 全过。A/B 各阶段输出逐字节一致。
- **实测**（配对 binary+lib，hyperfine 12 轮均值，release JIT=1，基线为
  fast-exit 版链式 hashmap）：`map_fill` 212.3→**106.7 ms（1.99×）**、
  `map_ops` 368.2→**201.0 ms（1.83×）**；noop/list_fill/obj_fill/alloc_list/
  alloc_obj 均在噪声内（无回归）。对照 Go：`go_map_fill` 100.2 ms（现 1.06×）、
  `go_map_ops` 136.2 ms（现 1.48×，原 2.7×）。
- **剩余瓶颈**：`map_ops` 与 Go 的 1.48× 差距主要在 megamorphic `kl_call_cfunc`
  分发误预测与 int-key hash 的完整槽位分发（候选 (b)），非表结构本身。
- **已知边界**：迭代期间修改 dict 仍不支持（与旧实现一致），但已做防御
  （见下方 review 修复）：缩容后迭代器安全停止、跳过已删槽位，不再越界读；
  用户类 key 的 `__eq__` 修改自身 dict 由 version 计数检测并重新查找，
  不再使用失效槽位（int/str 等内建 key 的 equal 无用户代码，不受影响）。

</details>

<details>
<summary><b>✅ Review 修复（2026-12-08，staged 代码审查后）</b></summary>

- **缩容抖动（性能缺陷）**：原 `count*4 < size` 即重建，但 `count` 落在
  `[size/6, size/4)` 区间时重建出的表大小不变 ⇒ 该区间内**每删一次都全表
  重建**，批量删除退化 O(n²)。修复：新增 `dictmap_size_for(count)`，
  `dictmap_del` 仅在「阈值通过 **且** 新表严格更小」时才 resize。
- **equal 重入失效槽位（越界风险）**：`dictmap_lookup` 调 equal（可能执行
  用户 `__eq__`）期间若 dict 被插入/删除/resize，缓存的 `ix/slot` 失效，
  旧代码仅重读 mask。修复：`DictMap` 新增 `version` 计数（插入/删除/resize
  各 +1），lookup 在 equal 前后比对，变化即 `goto restart` 整体重查。
- **迭代器越界（防御）**：`dictmap_iter_next` 增加 `next >= nentries` 检查
  （缩容后安全停止而非越界读），并对缓存槽位重扫跳过已删条目；
  `dictmap_iter_has_next` 同步边界检查。
- **新增测试**（`test_ut_dict_compact.kl` 10→14 例）：缩容滞后带删除正确性、
  迭代中删除前方槽位跳过、迭代中缩容不越界不死循环、`MutKey.__eq__` 在比较
  期间向自身 dict 插入 64 键触发 resize 后覆写仍保位保序（自引用泛型
  `dict[MutKey, int]` 字段可行）。
- **新增基准**：`bench/map_del.kl` + `bench/go/map_del.go`（1M 插入后逐一
  删除），守护缩容抖动回归。
- **注释修正**：`dictmap.h` 去掉 hashset 字样（hashset 未迁移）；
  `dictobj.c`/issue-145 的 `mm_malloc` 描述改为实际的 malloc 包装。
- **验证**：debug 692/692 lit、release 692/692 lit + 13/13 C 全过；
  新测试 14/14（解释器 / `KOALA_JIT=1` / ASan `detect_leaks=1` 均过，
  ASan 下 `map_del` 亦无越界无泄漏）。release JIT=1 hyperfine 8 轮：
  `map_del` **178.0 ms**（Go 206.9 ms，**1.16× 快于 Go**；修复前该基准
  在抖动带 ~17 万次删除 × O(50 万) 重建，分钟级）；`map_fill` 114.4 ms、
  `map_ops` 205.3 ms，与修复前 106.7 / 201.0 ms 在噪声内（version 计数
  无可见开销）。

</details>

<details>
<summary><b>⚠️ 已知限制 / 边界</b></summary>

- 必须保留 `kl_call_slot` 的 `stack_top` 预留 / 恢复（保护调用者 out-arg 区，
  native 函数可能重入 Koala），缓存只省分发、不改栈契约。
- **根本限制**：运行时缓存（无论 primitive 快路径、内建直调还是单态 IC）只能省
  「槽表查找 + 分发调用」，省不掉 helper 的 `args[3]` 拷贝 / `__ks()` / 写 `cf->pc` /
  `stack_top` 契约 / `kl_typeof`。后者在 `alloc_list` 占 32% Ir，是真正大头。
- 要大幅提升须**编译期去虚化**（JIT 直接内联发射 native 调用，免 helper），但泛型
  类型擦除（无 `list[int]` 单态化、无 `TP_FLAGS_FINAL`）使编译期无法确定接收者类型。
- 具体类型槽位调用点天然单态（Koala 仅 trait 可作 base，无类继承），IC 命中率近 100%，
  故 ~1.0× 已是运行时 IC 的上限，而非实现不佳。

</details>