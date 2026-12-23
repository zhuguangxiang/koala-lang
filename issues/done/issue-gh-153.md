# gh-153. cms STW 握手被 dict 扩容无轮询 memcpy 拉长（map 系 pause_max 反劣 stw 2.7×）

→ [返回索引](../issues.summary.md)

- [x] 修复 dict 扩容路径的安全点粒度（entries memcpy 分块轮询 + resize 循环排查），cms map 系 pause_max 回到 ≤1ms 量级（2026-12-23 已实施并验证：map_ops/map_fill/map_del cms pause_max 6.045/5.956/6.311 → **0.822/0.463/0.252ms**，反超 stw 3–9×）
- [x] 新增时延回归测试（`test/test-run/test_gc_cms_dict_grow.kl` cms/stw×P1/P4 四模式 + bench 时延复测）；原拟「扩容中停世界握手时延上界」C 单测改为 lit 正确性回归（白盒 harness 无 ks/shadow-stack 无法驱动 dictmap，计时门槛易抖，详见修复方案节）

---

### 详细描述

<details>
<summary>📋 现象</summary>

co_perf 时延补测（2026-12-23，release JIT 预编译 `.klc`，`KOALA_GC_DEBUG=stats`，每配置 3 轮取最坏；pause 口径：cms=stw1+stw2/周期，stw=整周期 elapsed）：**cms 最大停顿普遍低一个数量级，唯独 map 系反劣于 stw 约 2.7×**。

| bench | P | stw pause_max (ms) | cms pause_max (ms) | cms/stw | stw pause_sum/run | cms pause_sum/run |
|---|---|---|---|---|---|---|
| alloc_obj | 1 | 15.760 | **0.694** | 22.7× 优 | 37.36 | 0.83 |
| alloc_list | 1 | 3.054 | 2.489 | 1.2× 优 | 5.24 | 4.41 |
| map_ops | 1 | 2.267 | **6.045** ⚠️ | **0.37× 劣** | 5.03 | 12.14 |
| map_fill | 1 | 2.227 | **5.956** ⚠️ | 0.37× 劣 | 4.58 | 12.28 |
| map_del | 1 | 2.314 | **6.311** ⚠️ | 0.37× 劣 | 8.24 | 18.20 |
| str_concat | 1 | 0.334 | 0.086 | 3.9× 优 | 1.03 | 0.54 |
| str_span | 1 | 0.537 | 0.083 | 6.5× 优 | 5.42 | 0.52 |
| alloc_mt | 1 | 1.988 | 0.203 | 9.8× 优 | 55.64 | 0.71 |
| alloc_mt | 2 | 4.043 | 0.233 | 17.4× 优 | 64.44 | 0.51 |
| alloc_mt | 4 | 4.638 | 0.249 | 18.6× 优 | 66.30 | 0.40 |
| alloc_mt | 8 | 6.763 | **0.309** | 21.9× 优 | 66.09 | 0.53 |

map_ops cms 各周期 **stw1 = 1.69 / 1.70 / 3.25 / 6.03ms**，随 used 5/10/20/40MB 线性增长（≈0.15ms/MB），而 roots_ms 恒 ~0.005ms、stw2 恒 ~0.02ms → 时间花在 STW-1 停世界握手等待 mutator 到达安全点（`gc_wait_stopped`），不是标记本身。全部输出逐位正确、f1/f2 回退全 0——**时延缺陷，非正确性 bug**。

</details>

<details>
<summary>🔬 根因（已证实：gdb 断点 + 寄存器 + 代码）</summary>

**dict entries 翻倍 memcpy 是触发分配后紧跟的无安全点轮询 C 段，STW-1 握手被迫等它跑完。**

1. **代码路径**（`src/objects/dictmap.c` dictmap_set 增长分支）：`nentries == capacity` → `dictmap_entries_alloc(cap×2)`（**GC 分配，minor 触发在此异步 kick GC 线程**）→ `memcpy(旧 entries, nentries×32B)`（20MB 级）→ `dictmap_publish_entries`（O(1)）。整段无 `kl_safepoint_poll`；`dictmap_resize` 循环在 kick 之前跑完，等待主体是 memcpy。
2. **gdb 实证**（断 `memcpy if $rdx > 1000000`，map_ops cms 全程 5 次命中）：1.25MB memcpy（首次触发前）GC 线程在 `pthread_cond_wait` 空闲（rdi=gc+2984=cond futex，对照命中）；**2.5/5/10/20MB memcpy（恰对应 4 个 GC 周期）GC 线程全部阻塞在裸 syscall futex，rdi=gc+3080=`gc.nstopped`**——即 `gc_wait_stopped` 的 STW-1 握手等待（GC 线程侧 futex_wait 仅此一处，gc_cms.c:2250；另一处 2182 是 mutator 等 gc.active）。同时 mutator 栈：`__memcpy_avx_unaligned_erms ← dictmap_set ← _dict_insert ← kl_jit_slot3`。
3. **比例吻合**：stw1 ≈ memcpy 带宽（0.15ms/MB ≈ 6.7GB/s），20MB 拷贝数 ms 与 stw1 6.03ms 一致。
4. **stw 单 P 免疫的原因**：`gc_collect` 单 P 内联回收（gc_cms.c:2427），在分配点干净处同步停，不存在异步握手暴露面；cms 异步 kick 把「触发分配之后的无轮询 C 段剩余时长」计入 STW-1。

证据留档：`/tmp/coperf/gdb_memcpy2.log`、`/tmp/coperf/latency.md`、`lat_*.stats`（会话级临时路径，关键数据已摘录本单与 results-coperf-cms.md）。

</details>

<details>
<summary>🧪 最小复现</summary>

```bash
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
KOALA_THREADS=1 KOALA_GC_MODE=cms KOALA_JIT=1 KOALA_GC_DEBUG=stats \
  build/release/bin/koala bench/map_ops.kl
# stderr：stw1 逐周期 1.7→6.0ms 随堆增长，roots 恒 ~0.005ms
# 对照 KOALA_GC_MODE=stw：pause=整周期，最大 2.3ms
```

gdb 验证脚本（memcpy 条件断点 + 双线程栈/寄存器 dump）见根因节；注意 koala 安全点用保护页 SIGSEGV，gdb 下需 `handle SIGSEGV nostop noprint pass`，否则误报崩溃。

</details>

<details>
<summary>💥 影响范围</summary>

- cms 单 P map 系（map_ops/map_fill/map_del）pause_max 反劣 stw 2.7×（6.0 vs 2.3ms），pause_sum 2.4×；吞吐影响小（墙钟 ±4%），纯时延问题。
- alloc_list 轻度同因（list backing 增长 memcpy，cms pause_max 2.49 vs stw 3.05ms）。
- **stw 多 P 原理上同样暴露**（也走 stop_world→wait_stopped 握手），alloc_mt 无 dict 未测出；stw 单 P 内联免疫。
- 一般化：任何「触发分配后紧跟的长 C 段」（扩容拷贝、resize、sort 等）都会拉长 cms/stw 多 P 的 STW 握手，属安全点粒度设计缺口，非 cms 独有。

</details>

---

### 修复方案

<details>
<summary>🛠 候选方案（已按 1+2+3 实施）</summary>

1. **entries memcpy 分块 + 块间安全点轮询**（如每 4096 条）：新块未 publish 前旧块仍是标记可见的一致态、新块黑新免 shade，中途停大概率安全——需设计评审确认 STW-1 根快照与并发标记对「部分填充新块」的处理。
2. **dictmap_resize 循环插轮询**：中途态为部分紧凑 + WB shade（代码已为并发标记做 shade），需论证停点一致性。
3. **排查同类暴露面**：list backing 增长、sort、其它长 C runtime 循环，统一安全点粒度规范。
4. 远期：信号式异步抢占（Go 1.14 风格）可根治，但属大改，不在本单范围。

</details>

<details>
<summary>🧱 实施（2026-12-23，已完成）</summary>

**改动文件**：`src/objects/dictmap.c`、`src/objects/listobj.c`（运行时 C，编译器无关）。

1. **dictmap.c**：新增 `DICTMAP_POLL_CHUNK 4096` 与 `dictmap_copy_entries`（分块 memcpy + 块间 `kl_safepoint_poll`）。
   - `dictmap_entries_alloc`：`kl_gc_protect(&b)` 挂根 + 初始化循环分块轮询（cap≥4096 才可能中途停）。
   - `dictmap_set` 增长分支 / `dictmap_resize` 收缩分支：`DictEntries *b = NULL; kl_gc_protect(&b); b = entries_alloc(cap); dictmap_copy_entries(...); publish`。
   - `dictmap_resize` 紧凑循环与 tail 清空循环：每 4096 次迭代 `kl_safepoint_poll`。
2. **listobj.c**：新增 `LIST_POLL_CHUNK 4096`；`expand_capacity` 把新 backing 一并挂根（`kl_gc_protect(&list, &array)`），memcpy 分块 + 块间轮询。

**中途停安全性论证**（实施前评审确认）：
- **挂根**：未 publish 的新块仅存于 C 局部，今天「无轮询」恰好让 STW-1 等不到中途态；引入轮询后必须挂根，否则 STW-1 根扫描会把白色新块当垃圾扫掉 → use-after-free。用 shadow stack（`kl_gc_protect`，`gc_mark` 按 GCHeader kind 分发，OBJECT/VALUES payload 均可挂根，先例 listobj.c:442）。
- **零填充尾**：chunk 阈值 4096 条（dict ~160KB / list 64KB）远大于 `GC_SMALL_MAX=2048`，故可能中途停的块必走 large 路径（calloc 清零）；已填前缀之外的槽 tag=0=`TAG_NIL`，标记器跳过。小块（cap<4096）单块无轮询，不会中途停。
- **不丢引用**：拷贝/初始化期间旧块仍 published 且被标记，新块每个 ref 在旧块仍存活；memcpy 只覆盖 no_value 槽（SATB 无需 shade 旧值）。并发 CO_MARK 扫描新块时 `gc_mark_value` 双读处理在途槽写（tag/obj 各自 8B 对齐原子，0→终值，无垃圾指针）。
- **resize 中途态**：紧凑循环源槽未清（tail 循环才清，且先 shade），entries 为活引用超集，重复标记幂等；indices 旧值到 publish 才换；ni 为 malloc 非 GC。停点标记安全。
- **轮询点无锁**：均在 `gc_wb_shade`/`gc_alloc` 返回后的循环边界，不持 gc.lock，避免与 STW 握手死锁。segv_handler 按故障地址（poll page）判定，与 PC 无关，原生 C 代码轮询有效。

</details>

<details>
<summary>📈 验证结果（2026-12-23）</summary>

**时延复测**（release JIT `.klc`，`KOALA_GC_DEBUG=stats`，3 轮取最坏；`/tmp/coperf/latency_fix.md`、`fix_*.stats`）：

| bench | P | stw pause_max | cms pause_max（修复前→后） | cms pause_sum/run（前→后） |
|---|---|---|---|---|
| map_ops | 1 | 2.679 | 6.045 → **0.822** | 12.14 → 1.015 |
| map_fill | 1 | 1.962 | 5.956 → **0.463** | 12.28 → 0.892 |
| map_del | 1 | 2.201 | 6.311 → **0.252** | 18.20 → 0.635 |
| alloc_list | 1 | 2.190 | 2.489 → 2.247 | 4.41 → 3.866 |

- **map 系握手等待消除**：map_ops cms 逐周期 stw1 从 1.69/1.70/3.25/6.03ms → **0.164/0.071/0.059/0.062ms**（仅剩 roots 扫描）；pause_max 全部 ≤1ms，反超 stw 3–9×。f1/f2 全 0，输出逐位正确（map_ops=499999500000 等）。
- **alloc_list 残差非本单**：stw1 已修复（≤0.2ms），残差 pause_max ~2.2ms 在 **stw2 remark**（append 的 WB 记录排空，∝脏引用），与 stw 持平，属 remark 吞吐另题。
- **吞吐无回归**：map_ops cms 0.21–0.27s vs stw 0.22–0.26s（轮询每 4096 条一次读 + 每次扩容一个 shadow-stack 帧，开销可忽略）。
- **全量回归三套全绿**：debug/release/asan，lit 745 过 0 败（含新测试，总数 746）、C 18/18·18/18·17/17、0 ASan 报告。

</details>

<details>
<summary>✅ 测试用例（已新增）</summary>

- **正确性回归（已新增）**：`test/test-run/test_gc_cms_dict_grow.kl`，cms/stw × THREADS=1/4 四模式，`KOALA_GC_MAX=8M`。Part A 纯 int dict 三轮 grow→readback→clear（entries_alloc 为增长期唯一 GC 分配，异步 kick 恰落在 init/copy 轮询窗）；Part B 对象值 + churn worker 驱动周期（外部 kick 可落 resize 中途）；Part C list backing 增长。读回求和验证无值被提前清扫（debug VERIFY/asan 亦兜底）。**这是对新轮询行为（中途停）的正确性守卫**——旧代码无轮询不会中途停，正确性风险恰由本修复引入，故需此回归。
- **时延复测（bench，非 gate）**：map 系 + alloc_list 3 轮取最坏，断言 cms pause_max ≤1ms（修复前 6ms 失败态留档于上表）。计时门槛不进 lit gate（CI 抖动易假阴），以 bench 留档为准。
- **原拟 C 握手单测的偏差**：白盒 `test_gc_cms.c` 直接 include gc_cms.c、stub co、**无 ks/shadow-stack**，无法驱动需要 `kl_gc_protect` 的 dictmap；且「握手时延上界」计时断言易抖。故以 lit 正确性回归 + bench 时延复测替代，覆盖等价（中途停正确性 + 时延量化）。

</details>

<details>
<summary>🔗 关联</summary>

- gh-152（cms 全类型验收放开与快照默认翻转，决策 B）：本单为其拍板材料中发现的时延缺陷，map 系停顿反劣应记入已知取舍或先修。
- gh-146（CMS 并发 GC 总跟踪，已归档）：安全点握手协议出处。
- 数据留档：`test/test-bench/gc/results-coperf-cms.md` §3.1；报告 `docs/koala_co_perf.md` §16.3。

</details>
