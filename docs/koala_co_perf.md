# Koala vs Go 协程与 JIT 性能对比报告（release JIT）

> 日期：2026-12-06（重测刷新）
> 对比对象：Koala（**M:N 调度**，`KOALA_THREADS=1` 单 P 公平对比）vs Go 1.26.8（`GOMAXPROCS(1)`）
> 测试环境：Linux x86_64，22 核，31 GB RAM，`vm.max_map_count=1048576`
> Koala 口径：**仅 release 构建 + JIT**；计算基准开 `--domtree --unroll --recursive-self-inline` 全优化。不再列 debug / 解释器。
> 关联文档：[`concurrency_design.md`](./concurrency_design.md)
> 优化进展：S1（str_concat 零拷贝）/ M1（DictEntry malloc）已提交，见 §13。

---

## 1. 结论速览

| 维度 | Koala (release JIT) | Go | 结论 |
|---|---|---|---|
| **切换时间** | ≈ 70 ns/switch | ≈ 66 ns/switch | ≈ 平手（Koala 略慢 1.06×） |
| **单协程内存** | ≈ 4.58 KB/task | ≈ 2.68 KB/goroutine | Go 约 1.7× 更省 |
| **最大协程数** | guard-on ≈ 52 万；guard-off ≥ 110 万 | ≥ 400 万（10.2 GB） | Go 数量上限高 |
| **创建吞吐** | ≈ 10–12 万/s | ≈ 50–62 万/s | Go 约 5× |
| **递归/分支计算** | fib/ack 胜 Go | tak 胜 Koala | 互有胜负 |
| **纯循环** | ≈ 平手 | ≈ 平手 | 相当 |
| **原生/runtime 负载** | 慢 2.6–3.3×（str_concat 经 S1 ≈ 平手） | 胜 | Go 领先（差距收敛中，见 §13） |

**一句话**：切到 M:N 后 Koala 切换不再领先 Go（≈ 平手）；内存/数量/创建仍逊于 Go；JIT 全优化在递归/分支计算（fib/ack）胜 Go，纯循环平手，tak 与原生/runtime 负载 Go 胜。

---

## 2. 调度模型差异（公平性基础）

| | Koala | Go |
|---|---|---|
| 模型 | **M:N**（work-stealing，`KOALA_THREADS=1` 单 P） | GMP，`GOMAXPROCS(1)` |
| 让出原语 | `co.yield_now()`（Fiber → Scheduler） | `runtime.Gosched()`（g → runq） |
| 栈 | 固定 8 KB + guard page（`KOALA_CO_GUARD=0` 可关） | 可增长，初始 2 KB |
| 抢占 | 协作式（函数序言栈检查） | 协作 + 异步抢占 |

> 单 P 协作式对比公平。Koala 现为 M:N（含 work-stealing deque），即便单 P，其调度路径也比简单 FIFO 重，故切换开销高于早期 N:1 原型（旧报告 ≈ 27 ns 已不适用）。

---

## 3. 切换时间（`co_switch.kl`，N = 2,000,000）

每次迭代两个协程各 `yield_now` 一次，`switches = 2N ≈ 4,000,003`。`ns/switch = elapsed_ns / switches`（程序内 `time.monotonic` 计时，排除编译/启动）。

| 实现 | elapsed | ns/switch（中位） |
|---|---|---|
| **Koala release JIT** | ≈ 280.4 ms | **≈ 70.1 ns** |
| **Go AOT** | ≈ 264 ms | **≈ 66.0 ns** |

> 5 次中位：Koala 73.0/72.8/70.1/67.9/68.1；Go 69/66/66/69/66。

### 3.1 分析
- 两者同为「保存寄存器 → 入队 → 取下一就绪 → 恢复寄存器」量级，**≈ 平手**（Koala 略慢 ≈ 1.06×）。
- Koala 切换走汇编 swap + M:N 调度器（work-stealing  deque 入队/出队），单 P 下仍比 Go 的 per-P runq 略重。
- 旧 N:1 原型 ≈ 27 ns 的「2.5× 快」结论在 M:N 下**不再成立**。

---

## 4. 内存占用（`co_idle.kl`，N 个挂起协程）

`/usr/bin/time -v` 测峰值 RSS（含 runtime 基线），`KOALA_THREADS=1 KOALA_GC_PARK=1e9`（禁 park GC）。

| 协程数 | Koala RSS（guard-on） | Go RSS |
|---|---|---|
| 10 万 | ≈ 450 MB | ≈ 265 MB |
| 50 万 | ≈ 2.24 GB | — |
| 100 万 | guard-on 超限（见 §5） | ≈ 2.56 GB |
| 400 万 | — | ≈ 10.24 GB |

**增量（斜率）**：Koala ≈ **4.58 KB/task**；Go ≈ **2.68 KB/goroutine**。Go 约 **1.7×** 更省。

### 4.1 分析
- Koala 每 task ≈ 4.58 KB RSS（8 KB 栈按需触页 + Task 对象 + 调度节点）。
- **guard-on 与 guard-off 的 RSS 几乎相同**：guard page 为 `PROT_NONE` 保留映射，不计入 RSS；其代价体现在 `vm.max_map_count`（§5），而非 RSS。
- Go 可增长栈初始 2 KB，空闲 goroutine 仅触少量页，故 ≈ 2.68 KB/g。

---

## 5. 最大协程数（上限探测）

| 实现 | 最大协程数 | 限制因素 |
|---|---|---|
| **Koala guard-on** | ≈ 52 万（524287 成功，60 万 rc=134 失败） | `vm.max_map_count`（栈 + guard ≈ 2 映射/task） |
| **Koala guard-off** | ≥ 110 万（4.81 GB，未推到 OOM） | 物理内存（栈来自 arena，非逐 task mmap） |
| **Go** | ≥ 400 万（10.24 GB，未推到 OOM） | 物理内存 |

### 5.1 分析
- guard-on：`2 × 524287 ≈ 1048574 ≈ vm.max_map_count(1048576)`，再加 runtime 基线映射即超限 → 上限 ≈ 52 万。
- guard-off：关闭 guard 后栈不再逐 task 占独立映射，**上限改由物理内存决定**（110 万仅 4.81 GB，仍可增）；与旧 N:1「guard-off 仍受 map_count 限 ≈ 100 万」不同。
- 提高 `vm.max_map_count` 可线性提升 guard-on 上限。

---

## 6. 创建吞吐（`co_idle.kl` spawn 阶段）

速率 ≈ `N / (墙钟 − sleep)`；Koala `co_idle.kl` 的 sleep = `200 + N/100` ms，扣除后仍含 park/唤醒/回收，故为**下界**。Go sleep 固定 200 ms。

| 协程数 | Koala 创建速率 | Go 创建速率 |
|---|---|---|
| 10 万 | ≈ 10 万/s | ≈ 53 万/s |
| 50 万 | ≈ 10 万/s | — |
| 100 万 | ≈ 12 万/s | ≈ 62 万/s |
| 400 万 | — | ≈ 59 万/s |

> Go 创建吞吐约 **5×** 于 Koala：Go goroutine 创建为轻量 runtime 调用；Koala 每 task 需 mmap 栈 + 建调度节点 + Fiber 上下文。

---

## 7. 公平性说明

- **单 P 对齐**：Koala `KOALA_THREADS=1` ↔ Go `GOMAXPROCS(1)`，均单核协作式，排除多核调度差异。
- **仅 release JIT**：Koala 取 release 构建 + JIT（计算基准开全优化），代表其生产最佳模式；不与 debug/解释器混比。
- **计时口径**：切换用程序内 `time.monotonic`（排除编译/启动）；计算用墙钟中位扣 noop 基线（§11）；内存用峰值 RSS。
- **栈模型差异**：Koala 固定 8 KB 栈 vs Go 2 KB 可增长栈，是内存/上限差异的主因，属设计取舍而非优化不足。

---

## 8. 总结

1. **切换 ≈ 平手**：M:N 调度器使 Koala 切换 ≈ 70 ns，与 Go ≈ 66 ns 相当，旧「2.5× 快」不再成立。
2. **内存/数量/创建 Go 领先**：Go 栈可增长（2.68 KB/g）+ 轻量创建，内存省 1.7×、创建快 5×、数量上限高。
3. **计算互有胜负**：JIT 全优化下 fib/ack（递归/分支）Koala 胜，tak Go 胜，纯循环平手。
4. **原生/runtime 负载 Go 领先（差距收敛中）**：alloc/map/str 受 runtime 与 GC 主导；S1 使 str_concat ≈ 平手、M1 使 map_ops 由 3.33× 收至 ≈ 2.9×（见 §13），alloc 仍 Go 快 ~2.6×。
5. **取舍**：Koala 固定栈 + M:N 利于确定性切换与简单实现；Go 可增长栈 + 成熟 runtime 利于海量轻量协程。

---

## 9. 复现步骤

```bash
# 构建 release（Ninja）
cmake -G Ninja -B build/release -DCMAKE_BUILD_TYPE=release -DSKIP_TESTS=ON
cmake --build build/release --target koala_out koalac_out -j22

# 环境（std 库路径 + release 动态库 + 同构建 koalac）
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
export PATH=$PWD/build/release/bin:$PATH

# §3 切换（单 P）
KOALA_THREADS=1 KOALA_CO_STATS=1 koala bench/co_switch.kl   # ns/switch = elapsed_ns / switches
go run bench/go/co_switch.go                               # 直接打印 ns_per_switch

# §4–6 内存/上限/创建（sed 改 N；guard-off 加 KOALA_CO_GUARD=0）
sed 's/const N = 100000/const N = 500000/' bench/co_idle.kl > /tmp/idle.kl
KOALA_THREADS=1 KOALA_CO_STATS=1 KOALA_GC_PARK=1000000000 /usr/bin/time -v koala /tmp/idle.kl
/usr/bin/time -v go run bench/go/co_idle.go

# §11–12 计算（预编译隔离编译开销，release JIT 全优化）
koala -c --domtree --unroll --recursive-self-inline -o /tmp/fib.klc bench/fib.kl
koala /tmp/fib.kl                                          # 墙钟中位（5 次）扣 noop 基线
go build -o /tmp/fib_go bench/go/fib.go && /tmp/fib_go
```

> 计时取中位（JIT/Go 5 次）；noop 基线 = 空 `main` 的 `.klc` / Go 二进制墙钟。`vm.max_map_count` 需 ≥ 1048576 以复现 §5 guard-on 上限。

---

## 10. 局限与口径

- **单机刷新**：22 核 / 31 GB 本机，中位数抑制抖动；绝对值随机器/负载变化。
- **noop 基线**：本次 Koala ≈ 4.1 ms、Go ≈ 1.2 ms（预编译 `.klc` + 热缓存），低于旧报告（8.8 / 4.7 ms）；纯计算 = 墙钟 − 基线。
- **§6 创建速率为下界**：`墙钟 − sleep` 仍含 park/唤醒/回收，非纯 spawn。
- **上限未推到 OOM**：guard-off ≥ 110 万、Go ≥ 400 万均为「已成功且仍有余量」，非真实极限。
- **仅单 P**：`KOALA_THREADS=1` 公平对比；多 P work-stealing 扩展性未测。
- **仅 release JIT**：不含 debug/解释器；计算基准开全优化（`--domtree --unroll --recursive-self-inline`）。
- **基准规模固定**：fib(40)、ack(3,10)、tak(32,16,8)、loop-sum/sum 1e8、alloc_list 2M、alloc_obj/map_ops 1M、str_concat 20000。

---

## 11. JIT 计算基准（Koala release JIT vs Go AOT）

### 11.1 方法
`koala -c --domtree --unroll --recursive-self-inline -o x.klc bench/x.kl` 预编译隔离编译开销，运行 `.klc`（JIT 开）；墙钟中位（5 次）扣 noop 基线（Koala 4.12 ms / Go 1.22 ms）得**纯计算**。Go 为 `go build` AOT 二进制。

### 11.2 结果（纯计算，ms）

| 基准 | Koala release JIT | Go AOT | 对比 |
|---|---|---|---|
| fib(40) | 286.8 | 362.8 | **Koala 1.26×** |
| ack(3,10) | 90.0 | 192.5 | **Koala 2.14×** |
| tak(32,16,8) | 71.0 | 48.9 | **Go 1.45×** |
| loop-sum 1e8 | 22.0 | 23.0 | ≈ 平手 |
| sum 1e8 | 24.5 | 23.6 | ≈ 平手 |

> 原始墙钟（含启动，ms）：fib K290.9 / Go364.0；ack K94.2 / Go193.7；tak K75.2 / Go50.1；loop-sum K26.1 / Go24.2；sum K28.6 / Go24.8。

### 11.3 正确性（Koala 与 Go 输出逐位一致）

| 基准 | 输出 |
|---|---|
| fib | 102334155 |
| ack | 8189 |
| tak | 9 |
| loop-sum / sum | 5000000050000000 |

### 11.4 分析
- **fib / ack（递归 + 分支）**：Koala JIT 胜（1.26× / 2.14×）。递归自内联 + 支配树 + 展开使热递归路径接近原生。
- **tak（三分支递归）**：Go 胜 1.45×；其分支结构 Go AOT 编译更优，Koala JIT 收益有限。
- **loop-sum / sum（纯循环）**：≈ 平手；JIT 与 AOT 都生成紧循环，差异在噪声内。
- 全优化对纯循环增益最大（解释器 → JIT 可达 10×+），对递归次之；本表仅列 release JIT 终态。

---

## 12. Go 主场基准（runtime / 分配 / GC 主导）

### 12.1 方法
同 §11（预编译 `.klc`，release JIT 全优化，墙钟中位扣 noop 基线）。这类负载由 runtime 分配/哈希/字符串操作主导，JIT 收益甚微。

### 12.2 结果（纯计算，ms）

> 本表为 **S1/M1 优化前基线**；优化后进展与受控 A/B 见 §13。

| 基准 | Koala release JIT | Go AOT | 对比 |
|---|---|---|---|
| alloc_list 2M | 63.2 | 23.9 | **Go 2.65×** |
| alloc_obj 1M | 166.4 | 61.9 | **Go 2.69×** |
| map_ops 1M | 398.1 | 119.6 | **Go 3.33×** |
| str_concat 20000 | 105.2 | 25.2 | **Go 4.17×** |

> 原始墙钟（ms）：alloc_list K67.4 / Go25.1；alloc_obj K170.5 / Go63.2；map_ops K402.2 / Go120.8；str_concat K109.3 / Go26.5。

### 12.3 正确性（Koala 与 Go 输出逐位一致）

| 基准 | 输出 |
|---|---|
| alloc_list | 1999999000000 |
| alloc_obj / map_ops | 499999500000 |
| str_concat | 20000 |

### 12.4 分析
- 分配/哈希/字符串由 **runtime 与 GC** 主导，JIT 几乎不增益（≈ 解释器）；Go 成熟 runtime 领先 **2.6–4.2×**。
- `alloc_obj` Koala ≈ 166 ms（旧 co 报告 ≈ 88 ms）：当前 GC 对象分配路径更重，差距拉大。
- `str_concat` O(N²) 拷贝 + 大量临时串；**S1 已去掉 scratch 二次拷贝（4.42×，≈ 平手 Go，见 §13.1）**，剩余 O(N²) 需可变缓冲/rope。

### 12.5 GC 行为（更新）
- `str_concat` N=50000（≈ 1.25 GB churn）：**Koala release JIT 成功**（rc=0，输出 50000），无 GC-max panic。
- 旧报告「Koala 触 GC 上限 panic、Go 自动回收」的缺口在**当前 koala-lang 不成立**（已具备分配触发 GC / 更高默认上限）。该节由「缺口」改为「已对齐」。

---

## 13. Runtime 热点优化（S1 / M1，已提交）

> §12.2 为优化前基线。本节记录两项经 callgrind 定位、受控 A/B 验证的 runtime 热点优化（仅改 `src/objects/`，零编译器影响）。

### 13.1 S1 — str_concat 零拷贝（`strobj.c::_str_add`）
- **改动**：拼接结果直接写入 `gc_alloc_bytes` 缓冲，去掉临时 `Buffer` scratch 与 `kl_val_str_from_buf` 的二次 memcpy；`nchars`/`ascii` 由两操作数继承（拼接不改变字符数与 ASCII 性）。
- **效果**：受控 A/B **118.7 → 26.9 ms（4.42×）**；本次复测纯计算 ≈ **17.0 ms**（§12 口径，noop 基线 6.5 ms）。Go 优势由 **4.17× 收敛至 ≈ 平手**。
- 仍是 O(N²) 拷贝（不可变串语义），但常数大幅下降；进一步需可变缓冲/rope（见 §13.4）。

### 13.2 M1 — DictEntry 改 malloc（`dictobj.c`）
- **改动**：`DictEntry` 用裸 `malloc`/`free` 替代 `mm_alloc`/`mm_free`。每字段均显式初始化（`key`/`value` + `hashmap_entry_init`），无需清零；entry 生命周期完全限于 dictobj.c（hashmap 仅经回调释放），故运行时-only。
- **效果**：callgrind map_ops **1,682,170,635 → 1,453,180,377 Ir（−13.61%，−229M）**；hyperfine 25 次交错 A/B **407.55 → 355.76 ms（1.146×，min 1.137×）**。`pthread_mutex_lock/unlock`（110.5M）、`mm_alloc/mm_free`（61.2M）、`__libc_calloc2` 热点消失，memset 22.7M → 3.67M。Go 优势由 3.33× 收敛至 ≈ 2.9×。
- 单会话墙钟受负载/热漂移影响，modest 增益须交错 A/B 才稳定可见（本次复测 map_ops 墙钟 ≈ 416 ms，与基线会话不可直接比绝对值）。

### 13.3 方法论与正确性
- **度量**：callgrind Ir（确定性，不受漂移影响）+ hyperfine 交错 A/B（同会话交替 before/after `libkoala.so`，控制机器漂移）；perf 不可用。
- **正确性**：map_ops `499999500000`、str_concat `20000` 逐位一致；release+debug 构建 exit 0；lit **689/689**、ctest **13/13**（两模式）。

### 13.4 后续杠杆（未实施）
- **Level 2 单态槽 IC**（alloc_list）：`JitEntry` 增 `SlotIC{tp,fn}` 数组，按相对 pc 索引，`emit_slot3` 内嵌 `&ic[pc]`，命中直调 `fn`、miss 回填（仅写数据，无代码补丁）。预期 dispatch 144 → ~53 Ir，alloc_list ~2×。
- **A1/A2**：GC 单 P 快路径、`gc_used_total` 一次计算。
- **L4**：DictEntry arena + 内联 int hash；**S2**：bytes 用 malloc 替代 calloc。
- **src/objects 其余 mm_alloc 分类**（暂缓）：hashset/linkedlist/listobj scratch 可改 malloc；strobj/bytesobj scratch 可复用 GC 缓冲；typeobj slots 须保持清零；modobj/funcobj 跨模块不动。
