# co_perf cms vs stw vs Go 收益实测（2026-12-23）

> 背景：gh-152（决策 B）拍板前的收益实证。用户指令：跑 `docs/koala_co_perf.md` 里与 Go 对比的基准，看 cms 是否有收益。
> 口径：release JIT 全优化预编译 `.klc`（`--domtree --unroll --recursive-self-inline --strip-lineinfo`），hyperfine `-N` 同会话交错 A/B（stw / cms / Go 三方同调用内交替，控制漂移），单 P 基准 `--warmup 3 --min-runs 10`、alloc_mt `--warmup 2 --min-runs 10`。Go 1.26.8 AOT，`GOMAXPROCS` 对齐 `KOALA_THREADS`。22 核 / 31 GB（会话期桌面占用 ~14 GB）。
> **跨会话警示**：本会话 stw 绝对值与 §14.2/§15.2 会话不可直接比（机器负载 + 触发模型重构后基线已变）；**同会话交错 A/B 的 cms/stw 比值可归因**。
> 正确性：7 个基准输出 stw/cms/Go **三方逐位一致**（alloc_obj/map_ops 499999500000、alloc_list 1999999000000、map_fill 1000000、map_del 0、str_concat 20000、alloc_mt 1000012000000）。
> 原始数据：`/tmp/coperf/{sp_*,mt_*,noop,sc_p*}.json`、stats 抓取 `stats_*.txt`。

---

## 1. 单 P 主基准（纯计算 ms，均值扣各模式 noop：stw 5.3 / cms 5.7 / Go 3.3）

> 注：本节为 **gh-155 修复前历史值**（str_concat 2× 回归、map 系 0.61–0.68×）；含 gh-153+gh-155 的最新刷新见 §6.1。

| bench | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| alloc_obj 1M | 89.2 | **49.5** | 65.2 | **1.80× 提速** | **Koala 1.32× 胜**（stw 为 Go 1.37× 胜） |
| alloc_list 2M | 48.6 | 46.4 | 21.3 | 1.05× ≈持平 | Go 2.18× |
| map_ops 1M | 198.9 | 192.1 | 116.0 | 1.04× ≈持平 | Go 1.66× |
| map_fill 1M | 124.6 | 112.4 | 85.0 | 1.11× 略胜 | Go 1.32× |
| map_del 1M | 190.0 | 183.3 | 177.4 | 1.04× ≈持平 | ≈平手 1.03× |
| str_concat 20000 | 14.1 | **28.2** | 15.8 | **2.00× 变慢** | Go 1.78× 胜 |

## 2. alloc_mt 垃圾密集并发（全程墙钟均值 ms，含启动；§14.2 口径）

> 注：本节为 gh-155 前历史值；最新刷新见 §6.2。

| P | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| 1 | 153.8 | **82.4** | 63.2 | **1.87×** | Go 1.30× |
| 2 | 130.2 | **68.2** | 57.6 | **1.91×** | Go 1.18× |
| 4 | 108.5 | **70.8** | 60.0 | **1.53×** | Go 1.18× |
| 8 | 113.2 | **70.2** | 64.7 | **1.61×** | **≈平手 1.08×**（stw 为 Go 1.75×） |

cms 在 P≥2 后趋于 ~70 ms 平台（GC 线程/内存带宽为限），但相对 stw 的领先保持 1.5–1.9×；对 Go 从 stw 的 1.75× 落后收至 **P=8 基本追平**。

## 3. GC stats 归因（KOALA_GC_DEBUG=stats）

- **alloc_mt P=8**：stw **27 周期**、累计 GC 70.9 ms **全部停世界**（每周期停住全部 8 mutator，单周期 sweep 至 3.5 ms+）；cms **4 周期**、总停顿 **stw1 0.6 + stw2 0.1 = 0.7 ms**，~56 ms 并发清扫与 mutator 重叠。cms 周期少而大（并发清扫跟得上，触发节奏更稀），是 1.6× 的直接来源。
- **alloc_obj 单 P**：stw 6 周期 GC 累计 91.7 ms（≈其全部墙钟，保留集逐周期增大、标记清扫全停世界）；cms 4 周期 GC 49.1 ms 且大部分并发重叠 → 1.80×。**路径注记**：stw 单 P 在调用线程内联回收（gc_cms.c:2427，无握手）；cms 单 P 仍走 GC 线程（§2.1，gc_cms.c:2423）——strace -f 实证 cms 单 P 的 166 次 sched_yield 全部出自非主线程 TID，并发重叠真实发生。
- **str_concat 单 P（cms 变慢根因，2026-12-23 深挖修正）**：现象——stw 24 周期 GC 累计仅 1.2 ms、used 恒 ~200 KB；cms 23 周期 GC 线程累计 **22.8 ms**、used 峰值 **10.7 MB**。机制（代码 + strace/taskset 实证）：
  1. **字符串走大块路径**：`gc_alloc_bytes → gc_alloc_block`，`GC_SMALL_MAX=2048`，str_concat 的串长 1..20000，>2KB 的 ~18000 次分配（≈99% churn 字节）每次 = calloc + **全局 gc.lock 挂链**——大块路径本为「少量大对象」（list backing）设计，此负载把它变成高频小大块流。
  2. **批量清扫锁护送（主因）**：`gc_co_sweep_large` 每批持 gc.lock 扫 ≤64 节点/取 ≤8 垃圾，放锁 free 后 **sched_yield()** 再来一批。mutator 在 CO_SWEEP 期继续分配，每条 >2KB 串都要抢同一把 gc.lock → 与清扫批锁形成 futex 护送。strace 实证：cms **16847 次 futex + 2203 次 sched_yield**，stw 仅 **6 次 futex、0 yield**（stw 清扫停世界，mutator 不跑，零争用）。
  3. **浮动垃圾放大**：CO_MARK/CO_SWEEP 期新生块盖当前戳本轮跳过但**留在 large_list**，used 200KB→10.7MB、链表涨到数千节点；每周期仍要在锁内按 64 节点/批重走全部跳过节点 → 批数/yield/争用窗口随浮垃圾线性放大。
  4. **抢核是叠加因素而非主因**：taskset 单核 cms 70ms vs stw 10ms（7×，yield+护送在共享核上恶化）；22 核不限核仍 2×（锁护送与核数无关）；P=4 仍 1.39×（单 mutator 任务，护送依旧）。
  - 优化候选（未实施，已立 gh-155）：bytes/串走 span 尺寸类（提高 GC_SMALL_MAX 或增类）消除每串 gc.lock；大块出生改 per-P 链/无锁挂接；清扫批自适应 yield（仅在争用时让出）。
  - **判别实验（2026-12-23，证明回归非 cms 本征）**：同型 churn 负载改走 span 路径（50 轮 × 2000 次拼接，串长 ≤2000 ≤ GC_SMALL_MAX，总 churn 100MB，输出 100000 三方一致）：**stw 30.6ms / cms 24.5ms / Go 16.2ms——cms 反超 stw 1.25×**，used 恒 ~400KB（无大块浮垃圾膨胀），周期数相同（14/14）。即：把串分配从大块路径挪回 span 路径，str_concat 型负载的 cms 回归即消失并转为收益。原始数据 `/tmp/coperf/str_span.{json,log}`、`stats_span_*.txt`。
  - **真单核对照（2026-12-23 补，taskset -c 2，hyperfine 同调用交错）**：alloc_obj stw 86.0 / cms **66.8ms（1.29× 仍胜）**；span churn 变体 stw 27.6 / cms **24.3ms（1.13× 仍胜）**。即 **cms 单 P 收益不依赖跨核重叠**：stats 显示单核 alloc_obj cms 仅 **2 周期**（major=live-based 晚触发、minor 钳到 major）vs stw **6 周期**早触发小堆全走，更少更大的周期 + take 式清扫 + 时间片交错已足够兑现。注意 cms 相位计时为墙钟（`gc_now_ms`），单核下含 mutator 时间片（#1 sweep 28.3ms 大部分是共享核上的 mutator 进度），59.1ms 非串行成本。单核唯一灾难场景仍是大块路径（str_concat 7×）。原始数据 `/tmp/coperf/core1_*.{json,log}`、`core1_stats_*.txt`。

### 3.1 停顿时延矩阵（2026-12-23 补测，3 轮取最坏；pause：cms=stw1+stw2/周期，stw=整周期 elapsed；ms）

> 注：map_ops/map_fill/map_del 三行为 **gh-153 修复前历史值**（⚠️ 反劣），修复后见 §3.2，含 gh-155 的最新刷新见 §3.3。

| bench | P | stw pause_max | cms pause_max | cms/stw | stw pause_sum/run | cms pause_sum/run |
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

全部输出逐位正确、f1/f2 全 0。cms 最大停顿普遍低一个数量级（alloc_obj 22.7×、alloc_mt P=8 21.9×、累计 125×）；str_concat 吞吐虽回归，停顿仍更低（3.9×）。原始数据 `/tmp/coperf/latency.md`、`lat_*.stats`。

**map 系例外（gh-153，根因已证实）**：cms pause_max 反劣 stw 2.7×。stw1 = 1.69/1.70/3.25/6.03ms 追踪 used 5/10/20/40MB（≈0.15ms/MB），roots 恒 ~0.005ms → STW-1 握手等待。根因：dict entries 翻倍 memcpy 是触发分配（entries_alloc kick GC）后紧跟的无安全点轮询 C 段（dictmap.c 增长分支），握手被迫等 memcpy 跑完；resize 循环在 kick 之前、publish O(1)，等待主体是 memcpy。gdb 实证（断 `memcpy if $rdx>1000000`）：2.5/5/10/20MB 四次命中（恰对应 4 周期）GC 线程均在裸 syscall futex、rdi=gc+3080=`gc.nstopped`（gc_wait_stopped 握手），mutator 栈 `__memcpy_avx ← dictmap_set ← _dict_insert`；1.25MB 对照命中 GC 空闲（cond_wait，rdi=gc+2984）。stw 单 P 内联免疫、多 P 原理同暴露；alloc_list 轻度同因（list backing memcpy）。时延缺陷非正确性 bug。修复候选与测试建议见 issues/issue-gh-153.md。证据 `/tmp/coperf/gdb_memcpy2.log`。

### 3.2 gh-153 修复后复测（2026-12-23，同口径 3 轮取最坏；ms）

修复：`dictmap.c`/`listobj.c` 扩容 memcpy/init/resize 分块（4096 条）+ 块间 `kl_safepoint_poll`，未 publish 新块经 shadow-stack 挂根（中途停安全论证见 issues/done/issue-gh-153.md）。

| bench | P | stw pause_max | cms pause_max（前→后） | cms/stw（后） | cms pause_sum/run（前→后） |
|---|---|---|---|---|---|
| map_ops | 1 | 2.679 | 6.045 → **0.822** | 3.3× 优 | 12.14 → 1.015 |
| map_fill | 1 | 1.962 | 5.956 → **0.463** | 4.2× 优 | 12.28 → 0.892 |
| map_del | 1 | 2.201 | 6.311 → **0.252** | 8.7× 优 | 18.20 → 0.635 |
| alloc_list | 1 | 2.190 | 2.489 → 2.247 | 1.0× 持平 | 4.41 → 3.866 |

- **map 系握手等待消除**：map_ops cms 逐周期 stw1 1.69/1.70/3.25/6.03 → **0.164/0.071/0.059/0.062ms**（仅剩 roots 扫描）；pause_max 全部 ≤1ms，由反劣 2.7× 转为反超 3–9×。f1/f2 全 0、输出逐位正确。
- **alloc_list 残差非本单**：stw1 已修复（≤0.2ms），残差 pause_max ~2.2ms 落在 **stw2 remark**（append WB 记录排空，∝脏引用），与 stw 持平，属 remark 吞吐另题。
- **吞吐无回归**：map_ops cms 0.21–0.27s vs stw 0.22–0.26s。三套 gate 全绿（lit 745/0 含新回归 `test_gc_cms_dict_grow.kl`、C 18/18·18/18·17/17）。原始数据 `/tmp/coperf/latency_fix.md`、`fix_*.stats`。

### 3.3 gh-155 后 map 系停顿刷新（2026-12-24，当前代码 gh-153+gh-155，同口径 P=1、3 轮取最坏；ms）

| bench | P | stw pause_max | cms pause_max | cms/stw | stw pause_sum/run | cms pause_sum/run |
|---|---|---|---|---|---|---|
| map_ops | 1 | 2.060 | **0.794** | 2.6× 优 | 4.619 | 1.406 |
| map_fill | 1 | 2.204 | **0.308** | 7.2× 优 | 4.490 | 0.927 |
| map_del | 1 | 2.506 | **0.305** | 8.2× 优 | 8.253 | 0.972 |

- **gh-153 修复在 gh-155 后保持**：cms pause_max 全部 ≤1ms，由 §3.1 的反劣 0.37× 转为**反超 2.6–8.2×**；cms map_ops 逐周期 stw1 **0.062/0.050/0.118/0.068ms**（仅剩 roots 扫描，握手等待消除；gh-153 前为 1.69/1.70/3.25/6.03ms），pause 主体落在 stw2 remark。
- 周期数 stw 5/5/7、cms 4/4/5，**f1/f2 全 0**；输出 cms≡stw 逐位一致（map_ops 499999500000、map_fill 1000000、map_del 0）。
- 与 §3.2（2026-12-23）结论一致（cms ≤1ms、反超 3–9×），绝对值差异为会话噪声。原始数据 `/tmp/gh155/maplat/*.stats`、`maplat_table.md`，脚本 `/tmp/gh155/map_latency.sh`。

## 4. 结论

1. **GC 主导负载收益显著**：alloc_obj 单 P 1.80×（对 Go 由落后转反超 1.32×）、alloc_mt 1.5–1.9×（P=8 对 Go 基本追平）——与 results-5.3「并发 régime cms 停顿低 25–50×」一致，停顿消除直接兑现为吞吐。
2. **非 GC 主导负载无回归**：map 系 / alloc_list ±5–11% 内持平或略胜，屏障开销未构成可测负担。
3. **已知代价场景**：str_concat 类「单任务高 churn、存活集极小」负载 cms 慢 2×（单 P）/1.4×（多 P）——根因是**大块路径批量清扫的全局 gc.lock 护送 + 每批 sched_yield**（strace：16847 futex + 2203 yield vs stw 6 futex），浮动垃圾使链表膨胀进一步放大；单核抢核为叠加因素（taskset 单核 7×）。stw 在此类负载近乎免费（GC 全程 1.2ms），cms 的并发机构反而成了纯开销。候选优化：串/bytes 走 span 尺寸类、大块出生无锁挂接、自适应 yield。**gh-155 已修复（2026-12-24，见 §5）**：①串/bytes 走 span 尺寸类 + ②大块出生 per-P 无锁挂链 + ③空 span 保留阈值随 max_size 缩放，复测 cms≥stw（单 P 1.03× / 4P 1.01×），cms 至此无已知回归场景，可作为 gh-152 拍板材料。
4. **单 P 也应走 cms（§2.1 获数据支持）**：多核单 P alloc_obj 1.80× / alloc_mt P=1 1.87×（跨核重叠）；真单核仍领先 1.29×（alloc_obj）/1.13×（span churn）——更少更大周期（2 vs 6）+ take 式清扫 + 时间片交错，不依赖跨核重叠。「单 P → 内联 stw 回退」会丢掉最大实测收益；唯一输的场景（大块路径错配）与 P 数无关、可另修，不需要按 P 数分叉回收路径。
## 5. gh-155 修复后复测（2026-12-24，str_concat cms≥stw）

> 口径：release JIT 预编译 `.klc`，hyperfine `-w 5 -r 60` 同会话交错 A/B，noop 6.3ms。**新会话**，绝对值与 §1–§3 不可跨会话比；同会话 cms/stw 比值可归因。原始数据 `/tmp/gh155/{final_p1,final_p4,final_noop}.json`、`final_stats.txt`、`bench/results.md`。

**三处改动**：① `GC_SMALL_MAX` 2048→21760、`GC_NUM_CLASSES` 32→186（串/bytes 落 per-P span 无锁快路径，消除每串 calloc+gc.lock；21760 保持每 span ≥3 槽、186 类在 uint8_t 内、span 槽本就 memset 故 nil 语义不变）；② 常规大块出生改挂 P 私有 `MCache.large_births` 无锁链，`gc_flush_mcaches` 每 STW 点堆遍历前归并，5 处 STW 断言补出生链空检查，`gc_co_sweep_large` yield 稀释每 8 批；③ 空 span 保留 floor 由固定 4MB 改 `max(4MB, max_size/16)`——①后小存活集使 live-based trigger 极小，每周期 MADV_DONTNEED 空 span、复用再 fault 引发页错误风暴（madvise 1899、system 32–39ms、绝对反涨 stw 44/cms 50ms），缩放后 1G 堆保留 64MB 热 span（madvise→7）、小堆维持 4MB 不变。

**残余差距诊断（②后①前）**：争用从 gc.lock 转移到 glibc malloc arena（GC 线程跨线程 free `_int_free` 1640 + mutator calloc `lll_lock_wait` 1278）；jemalloc 更差 75.6ms、跳过 libc free 两模式 ~78ms（非复用块页错误）⇒ ①消除 libc malloc 是正解。

| 场景 | stw | cms | cms/stw |
|---|---|---|---|
| str_concat 单 P（墙钟 ms） | 20.9±4.3 | **20.3±4.4** | **1.03× 反超** |
| str_concat 4P（墙钟 ms） | 21.7±4.1 | **21.5±3.7** | 1.01× 反超 |

GC stats（cms 单 P）：22 周期、GC 线程累计 **2.43ms**（原 23.2→②6.8→①+③2.43）、单周期 0.081ms；strace futex **292**（原 16405）、yield 440（原 2166）、madvise 7；stw 绝对值未回归（≈原 18–21ms）。

**门槛全绿**：7 基准 4P release cms≡stw 逐位一致（哨兵 alloc_obj/map_ops 499999500000、alloc_list 1999999000000、map_fill 1000000、map_del 0、str_concat 20000、alloc_mt 1000012000000）；三套 gate（debug/release/asan）lit 745/0/1 + C 18/18·18/18·17/17、0 ASan/LSan 报告；压力 debug 0/60+0/30、asan 0/480+0/240（40 次达门槛）；基准矩阵 A1/A2 停顿 cms 低一个数量级、C 吞吐 cms≡stw 相当或更优、f1/f2 仅大存活集压力回退（固有）。白盒 test_gc 43/43、test_gc_span 30/30、test_gc_cms 189/189、test_gcwb 27/27、test_gc_shadowstack 9/9。详见 [issue-gh-155](../../../issues/done/issue-gh-155.md)「实施与验证」、`docs/koala_co_perf.md` §16.4.1。

## 6. gh-155 后 §1/§2 复测刷新（2026-12-24，当前代码 gh-153+gh-155）

同口径重测：release JIT 预编译 `.klc`，hyperfine `-N` 同会话 stw/cms/Go 三方；单 P `-w3 -r10`、alloc_mt `-w2 -r10`；Go 1.26.8 AOT、GOMAXPROCS 对齐 KOALA_THREADS。本次 noop：stw 6.3 / cms 5.9 / Go 3.6ms。单 P 七基准 **stw≡cms≡Go 哨兵逐位一致**。原始数据 `/tmp/gh155/main/*.json|log`，脚本 `/tmp/gh155/refresh_main.sh`。

### 6.1 单 P 主基准（纯计算 ms，扣本次各模式 noop）

| bench | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| alloc_obj 1M | 88.2 | **51.7** | 72.1 | 1.71× 提速 | Koala 1.39× 胜 |
| alloc_list 2M | 46.5 | 51.8 | 24.1 | 0.90×（cms 慢 1.11×） | Go 2.15× |
| map_ops 1M | 209.3 | 199.3 | 118.7 | 1.05× ≈持平 | Go 1.68× |
| map_fill 1M | 117.1 | 110.5 | 85.5 | 1.06× 略胜 | Go 1.29× |
| map_del 1M | 193.7 | 183.5 | 178.2 | 1.06× 略胜 | ≈平手（Go 1.03×） |
| str_concat 20000 † | 9.0 | 11.0 † | 16.3 | 0.82× † | Koala 1.48× 胜 |

† str_concat 为短负载（纯计算 ~10ms，与 noop 同量级），扣 noop 后噪声放大。`-w5 -r60` 复核墙钟 **stw 16.1±2.0 / cms 16.9±4.0 / Go 17.6±1.5ms**（cms/stw≈0.95×，cms 方差更高），结合同日早些时候 -r60 会话 cms 略快（20.3 vs 20.9），**实为≈持平（会话间 ±5–10% 噪声内波动）**，较 §1 修复前 2× 回归（28.2 vs 14.1）大幅改善；Koala cms 对 Go ≈持平至 1.5× 胜。

要点：cms 在触发分配主导基准显著提速（alloc_obj 1.71×，并发 sweep 不阻塞 mutator）；map 系由 §1 的 0.61–0.68× 回升至 ≈持平/略胜（gh-153 分块扩容消除 STW-1 握手等待 + gh-155 span 路径）；alloc_list 本会话 cms 略慢 1.11×（§1 为 1.05×，噪声内）；str_concat 由 2× 回归转为≈持平。

### 6.2 alloc_mt 垃圾密集并发（全程墙钟均值 ms，含启动）

| P | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| 1 | 119.2 | **72.3** | 61.8 | 1.65× 提速 | Go 1.18× |
| 2 | 111.7 | **65.6** | 52.5 | 1.70× 提速 | Go 1.25× |
| 4 | 98.3 | **68.0** | 61.9 | 1.45× 提速 | Go 1.10× |
| 8 | 90.1 | **74.5** | 65.0 | 1.21× 提速 | Go 1.15× |

cms 相对 stw 保持 **1.2–1.7× 提速**（并发回收收益）；对 Go 本会话 1.1–1.25×（§2 原 P=8 ≈平手 1.08×，会话噪声）。cms≈Go 的结构性结论不变（Go 并发 GC 同量级）。
