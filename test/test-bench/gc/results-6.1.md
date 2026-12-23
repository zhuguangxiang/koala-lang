# gh-146 6.1 dict entries GC 块化：验收与计数口径测量（§14 第 2 项）

date: 2026-12-23, host: Linux 7.0.0-48-generic（22 核）
bin: build/debug/bin/koala、build/release/bin/koala、build/asan/bin/koala
原始日志: /tmp/gc61_*.log（易失；关键数值以本文件与设计 §8.5/§10.2/§14 为准）

改动范围（生产代码）：`include/runtime/dictmap.h`、`src/objects/dictmap.c`、
`src/objects/dictobj.c`。entries 由 malloc/realloc 改 `gc_alloc` 的
`DictEntries` 块（内部类型 `dict_entries_type`，按 capacity 整块扫 key/value，
C1/M3）；`DictMap` 增 `owner` + `entries_blk`，换块统一
`dictmap_publish_entries` → `gc_wb_store_ptr`（旧块 shade 后本轮不 free）；
set/del/resize/clear/fini 全写点接屏障；hash/fmt/foreach 回调前复制 +
`kl_gc_protect*`。indices 仍 malloc（纯 int32，GC 不读）。

## 验收

| 门 | 结果 |
|---|---|
| debug gate（test-debug.sh） | lit **739 passed / 0 failed / 1 unsupported**；C 18/18 |
| release gate（test-release.sh） | lit **739 / 0 / 1**；C 18/18 |
| asan gate（test-asan.sh，detect_leaks=1） | lit **739 / 0 / 1**；C 17/17 |
| 新回归 lit `test_gc_cms_dict_satb.kl` | 4 RUN（cms/stw × {4,1}P @512K）全过 |
| 压力 `gc_cms_stress.sh all 40`（3 负载） | debug/release/asan 各 **基线 0/240 + 随机 0/120**，合计 **0/1080** |
| cms ≡ stw | 哨兵 `dict satb ok` 四配置一致，worker/main/merge 三组和校验通过 |

压力脚本本轮新增第三负载 `test_gc_cms_dict_satb.kl`（sentinel `dict satb ok`），
基线 512K/{4,1}P/percent100，随机 MAX 512K–2M / percent 50–200 / THREADS 1–4，
seed=146 可复现。

## 计数口径（§14 第 2 项）

entries 块计入 GC 堆的字节数 = `sizeof(GCLarge)` 48 + `sizeof(DictEntries)` 24
+ `cap * sizeof(DictMapEntry)` 40·cap = **72 + 40·cap**。三处独立实测吻合：

| dense cap | 块字节 | 观测来源 |
|---|---|---|
| 32 | 1352 | 微基准 per-dict 增量 |
| 64 | 2632 | stw OOM panic `used 600475 + 2632 bytes` |
| 256 | 10312 | stw OOM panic `used 276579 + 10312 bytes` |

微基准（/tmp/gc61_measure.kl，debug，MAX=64M/4P，每阶段前 `gc.collect()`）：
2000 个 dict，先空后各插 24 个 int→int entry。

| 阶段 | gc.used() | normal 块数 |
|---|---|---|
| 基线（仅 list 骨架） | 181.3KB | 30 |
| 2000 个空 dict | 432.4KB | 2035 |
| 各插 24 entry | 3.1MB | 4039 |

即 **每个非空 dict 恰增 1 个 GC 块**（+2004 ≈ 2000 entries + list 扩容等杂项），
字节增量 ≈2.6MB ≈ 1352 B/dict（cap 32）。空 dict 仍零 entries（首次插入才分配，
`dictmap_set` 懒分配），故空 dict 口径不变（≈128 B 的 dict 对象本体）。
改造前这部分存储是 malloc，**完全不进触发计数**；改造后 dict 密集负载的触发
次数与堆占用同步上升，且换块瞬间新旧两块并存至本轮 sweep。

## GC 触发次数（E2，2026-12-23 补测）

`KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行，`test_gc_cms_dict_satb.kl` @MAX=512K：

| 模式 | 4P | 1P |
|---|---|---|
| cms | 17（fallback 1） | 18（fallback 2） |
| stw | 16 | 18 |

与 6.3/6.4 的 collections（14/15）、linkedlist（16/17）同口径对照，两模式 ±1 一致
⇒ 存储改造对两模式同等生效（E2）。完整口径与 pre/post 对比限制见
[results-6.3.md](results-6.3.md)「GC 触发次数（E2）」节。

## 一次孤立 SIGABRT 的根因（非屏障缺陷）

现象：新回归在 lit 全套中偶发 `Aborted (core dumped)`、exit 134、stdout 空。
完整 stderr 复现后签名为 `panic: gc: out of memory, used N bytes exceeds max
524288 bytes`（哨兵只在末尾打印，故 stdout 空）。

- 原负载形状（100 worker × 150 entry，value 为独立 heap list）在 512K 下
  cms 0/20、**stw 1/20** OOM；抬到 1M 仍 cms/4 1/40（峰值 1.11M），2M 才稳
  但只剩 ~4 个周期。**两模式皆 OOM ⇒ 与 SATB 屏障无关**；约 500 次运行无任何
  VERIFY 失败或断言失败。
- 门控语义复核（`gc_cms_alloc_gate`，gc_cms.c:1556）：超 max 先 `force_full`
  再同步等一个**全新**周期（`gc_thread_main` 的 `target = gc.requests` 在周期
  开始时快照，故等待不会被在途周期顶替），仍超才 panic。满载下 GC 线程被
  CPU 争用饿死、mutator 分配速率超过回收速率，属真 OOM 而非漏等。
- 负载形状对比（12 路并行模拟 lit 全套争用，各 96 次）：

| 形状 | 单跑周期数 | 并行失败 |
|---|---|---|
| 100 worker × 150 entry | ~11（需 1M 堆） | 19/96（峰值 710K） |
| 300 worker × 48 entry | 17–22 | 10/96（峰值 839K） |
| 60 worker × 24 entry | 1–2（覆盖不足） | 0/96 |
| 100 worker × 24 entry + 显式 collect | 16 | 4/96 |
| **48 worker × 24 entry + 每 8 次主 dict 操作 gc.collect()** | **16** | **0/96** |
| 参照：既有 pressure 负载 | 11 | 0/96 |

定稿形状在 P=24 / P=32 各 192 次并行下亦 **0 失败**，且 512K 单跑四配置
（cms/stw × {4,1}P）各 40 次 0 失败。结论：小堆回归负载应按「小 dict +
显式 `gc.collect()` 驱动周期」组织（与 pressure 同构），而不是靠分配压力硬顶
触发阈值——后者在 entries 计入堆后会把 OOM 门当成覆盖手段。