# gh-146 6.2 hashset 改用 dictmap：验收与计数口径测量（§14 第 7 项）

date: 2026-12-23, host: Linux 7.0.0-48-generic（22 核）
bin: build/debug/bin/koala、build/release/bin/koala、build/asan/bin/koala
原始日志: /tmp/hs_gate_*.log、/tmp/e2_hashset_*.err、/tmp/cyc_hashset_*.err（易失；关键数值以本文件与设计 §8.5/§10.4/§14 为准）

改动范围（生产代码）：`include/runtime/hashset.h`、`src/objects/hashset.c`、
`include/runtime/dictmap.h`（仅注释）、`libs/std/builtin/hashset.kl`（仅 doc 注释）。
**`dictmap.c` 未改动一行**——屏障在 6.1 已接好，换底即继承。
`include/common/hashmap.h`、`src/common/hashmap.c` **未改动**（symtbl/parser 等仍在用）。

## 设计要点

set 就是「value 槽不用的 DictMap」：`HashSetObject.map` 由 `HashMap` 改为 `DictMap`，
`value` 恒存 `no_value`（nil tag，整块容量扫描天然跳过，只追踪 key）。
删除 `HashSetEntry` 与每元素一次的 `malloc`/`free`。

| API | 改造前 | 改造后 |
|---|---|---|
| `add` | `hashmap_get` 判存 + `malloc` + `hashmap_put` | `dictmap_set(..., &inserted)` 返回 inserted |
| `remove` | `hashmap_remove` + `free` | `dictmap_del` 返回值 |
| `__contains__` | `hashmap_get != NULL` | `dictmap_get != NULL` |
| `len` / `empty` | `map.count` | `dictmap_count()` |
| `clear` | `hashmap_fini` + `hashmap_init` | `dictmap_fini` + `dictmap_init` |
| `_mark` | 遍历链式节点逐个 `gc_mark_value` | `gc_mark(map.entries_blk)` |
| `_free` | `hashmap_fini` + 逐节点 `free` | `dictmap_fini` |
| 迭代器 | `HashMapIter` | `DictMapIter` |
| 7 个集合代数 | 三分支 × 手写 get/put/remove | 三分支保留，body 收敛到 `_hashset_put/_has/_del/_copy_all` |

equal 回调签名 `void*` → `TValue*`（与 `_dict_key_eq_` 同形），语义逐字保留
（int/float/uint/bool 快路径 + `kl_call_eq`）。hashset 快路径复用源 entry 的
`e->hash` 免重算；取自他人 entries 的 key **先复制 + `kl_gc_protect_value`**
再进 hash/eq 回调（§10.2 回调边界：用户代码可能换掉源块）。

`hashset.c` 925 → 795 行（−130），`malloc`/`free` 归零。

## 遍历顺序：无可观测行为变化（悬置项实证消解）

原「改 dictmap 后遍历顺序是否属语义承诺」待拍板。实测结论：**旧 `HashMap`
本就带 `ord_list`（ordered list）保插入序**，故换底**不改变遍历顺序**。

对照实验（`/tmp/hs_order2.kl`）：100 元素按 `(i*37)%100` 乱序插入 → 删除
`i%3==0` → 重插 0..49，打印完整遍历序列：

| 实现 | 结果 |
|---|---|
| 改造前（安装版 19:59，链式 HashMap） | 与改造后**逐字一致** |
| 改造后（本地新码，DictMap） | 同上 |

`hashset.kl` 原 doc 写「unordered / iteration order is unspecified」只是未据实
描述既有行为，本次改为「insertion order」属**文档纠正**，不是契约收紧、更不是倒退。

## 验收

| 门 | 结果 |
|---|---|
| debug gate（test-debug.sh） | lit **744 passed / 0 failed / 1 unsupported**；C 18/18 |
| release gate（test-release.sh） | lit **744 / 0 / 1**；C 18/18 |
| asan gate（test-asan.sh，detect_leaks=1） | lit **744 / 0 / 1**；C 17/17；**0 份 ASan 报告** |
| 新回归 lit `test_gc_cms_hashset.kl` | 4 RUN（cms/stw × {4,1}P @512K）全过 |
| 既有 hashset 单测 `test_ut_hashset.kl`（1797 行） | All tests passed |
| dict 侧回归（共用 dictmap）`test_ut_dict` / `_compact` / `_literal` / `test_gc_dict` | 4/4 All tests passed |

三套 gate 均 `^FAIL:` 0 行、编译 0 error。lit 计数由 743 → 744 即新增回归。

## 计数口径与**真实前后对比**（§14 第 7 项）

6.3/6.4 当时无法给出前后对比（改造前的树需 git 写操作重建）。本步**恰好可以**：
`build-debug.sh` 的 install 目标被注释，`~/.local/lib/koala/bin/koala`（19:59）
仍是**改造前实现**，与本地新码构成同一脚本的两侧对照。

脚本 `/tmp/gc62_measure.kl`（2000 集合）/ `/tmp/gc62_m200.kl`（200 集合）：
建 N 个 24 元素 int 集合并持有 → `gc.collect()` 读数 → 再建 N 个**空**集合 →
3 轮 clear+refill churn。**读数前必须 `gc.collect()`**（小块只在 `gc_refill`
结算，gc_cms.c:397，否则是下界）。int 是立即数，元素本身不计堆。

200 集合 × 24（KB 级精度，MAX=64M，cms 4P）：

| 观测点 | 改造前（链式 HashMap） | 改造后（DictMap） |
|---|---|---|
| 基线 normal / used | 37 / 184.7KB | 37 / 184.8KB |
| 建 200 个 24 元素集合后 | **239** / **204.5KB** | **439** / **488.9KB** |
| 再建 200 个**空**集合后 | **441** / 224.2KB | **641** / 514.9KB |
| 3 轮 churn 后 | 回到 239 / 204.5KB | 回到 439 / 488.9KB |

2000 集合 × 24 交叉验证（MAX=64M）：

| 观测点 | 改造前 | 改造后 |
|---|---|---|
| 建 2000 个后 normal / used | **2039**（+2002，**1 块/集合**）/ **373.1KB** | **4039**（+4002，**2 块/集合**）/ **3.1MB** |
| 再建 2000 个空集合 | 4041 / 561.5KB | 6041 / 3.4MB |
| 3 轮 churn 后 | 2039 / 373.1KB | 4039 / 3.1MB |
| checksum | 648000 | **648000**（一致） |

结论：

- **每非空集合 +1 个计入 GC 的块**（改造前只有集合对象计入，entries 是 malloc；
  改造后对象 + entries 块各一）。2000 集合 ⇒ **+2000 块、约 +2.74MB**。
- **空集合零 entries 存储**（首次 add 才分配），两侧都只 +1 块（对象本身）。
- **每集合新增计堆约 1456 B**（200 样本 KB 精度）：entries 块约 1424 B
  （cap32 请求 = 48 GCLarge 头 + 24 DictEntries 头 + 40×32 = **1352 B**，
  加尺寸类圆整）+ 对象尺寸类增长约 32 B（`DictMap` 比 `HashMap` 大）。
  2000 样本折算约 1434 B/集合，与 200 样本吻合（"3.1MB" 只有一位小数）。
- **churn 后精确回到基线**（块数与 used 都是），旧块被 sweep 回收，无累积。
- **cms 与 stw 全部读数逐字相同**，改造对两模式同等生效。

## GC 触发次数（E2，`KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行）

口径同 6.1/6.3/6.4：MAX=512K、显式 `gc.collect()` 驱动，负载取**新回归**
`test_gc_cms_hashset.kl`（48 worker × 24 元素 + 主线程代数风暴 + 类元素回调）。

| 配置 | collections | fallback 合计 |
|---|---|---|
| cms 4P | **12** | 0 |
| cms 1P | **13** | 1 |
| stw 4P | **12** | 0 |
| stw 1P | **13** | 0 |

**两模式逐轮完全一致（12/13）**，E2「对两模式同等生效」成立；cms 在 1P 下
1 次压力阀回退，stw fallback 恒 0。与既有三步同量级（collections 14/15、
linkedlist 16/17、dict_satb 17/18），差异来自负载形状而非机制。

## 压力（第六负载）与 cms≡stw 哨兵校验

`test/stress/gc_cms_stress.sh` 扩至 **6 负载**：WORKLOADS 追加
`test_gc_cms_hashset.kl`，sentinel 分支「hashset satb ok」。回归末尾加一行
确定性校验和 `print("sum:", total + bs + bs2)`（沿 pressure 负载的 `sum:`
形态），使两模式输出可逐字对照；lit CHECK 仍匹配哨兵行，不受影响。

`all 40`（seed=146，2026-12-23）：

| profile | 基线（512K/{4,1}P/pct100） | 随机（pct 50–200 / MAX 512K–2M / P 1–4） |
|---|---|---|
| debug | **0/480** | **0/240** |
| release | **0/480** | **0/240** |
| asan（detect_leaks=1） | **0/480** | **0/240** |

合计 **0/2160**，fail 文件 0 个；三 profile 的 random_manifest 各含 40 条
hashset 记录（第六负载确实入跑）。

**cms≡stw 哨兵校验**：hashset 回归在 cms/stw × {4,1}P @512K 四配置下输出
**逐字一致**（`sum: 13555980` + `hashset satb ok`），diff 三组两两全等。

## 两次自误（均非产品缺陷）

1. **2000 集合 @512K 必然 OOM**：首版测量脚本用 2000 集合跑 MAX=512K，
   四个配置全部 `rc=134`，`panic: gc: out of memory, used 545012 bytes
   exceeds max 524288 bytes`，**cms/stw 同一字节点、同样报错**。这正是 6.1
   已载明的口径陷阱（改造后存储计堆，大样本会撑爆小堆），非屏障缺陷。
   处置：E2 触发次数改在**回归负载**上测（与 6.1/6.3/6.4 一致），字节口径
   用 64M 大堆；512K 下的字节探针缩到 200 集合。
2. **安装版 vs 本地新码**：`which koala` 指向 `~/.local/bin/koala`（安装版），
   直接手动跑回归会打到**旧实现**上。gate 脚本自身用本地构建（lit.site.cfg
   的 `build_root` = build/debug）故 744/0/1 确实覆盖新码；手动复跑必须显式
   `./build/debug/bin/koala` 且 `LD_LIBRARY_PATH` 前置 `build/debug/lib`。
   另注意：`LD_LIBRARY_PATH` 优先于 RUNPATH，给安装版二进制导出新 lib 路径
   会让它**加载新运行时**——做新旧对照时必须用干净 env。