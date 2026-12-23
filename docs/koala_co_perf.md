# Koala vs Go 协程与 JIT 性能对比报告（release JIT）

> 日期：2026-12-09（map 系重测刷新：dictmap / fast-exit 落地，见 §13.5–13.6；上一版 2026-12-08 见 git 历史）；2026-12-11 GC span 分配器刷新见 §14；2026-12-17 NOSCAN + 透明大页刷新见 §15；2026-12-23 CMS 并发 GC 收益实测见 §16
> 对比对象：Koala（**M:N 调度**）vs Go 1.26.8（`GOMAXPROCS(1)`）
> 测试环境：Linux x86_64，22 核，31 GB RAM，`vm.max_map_count=1048576`
> Koala 口径：**仅 release 构建 + JIT**；计算基准开 `--domtree --unroll --recursive-self-inline` 全优化。不再列 debug / 解释器。
> 栈模型：含 issue #140（`MADV_GUARD_INSTALL` guard）、#141（task C 栈 512K / main G 8M 分离）、#142（C 栈顶与 VM 栈底共享物理页）；S1/M1 runtime 优化已在基线内（§13）。
> 关联文档：[`concurrency_design.md`](./concurrency_design.md)、[`Koala_Concurrency_Plan_zh.md`](./Koala_Concurrency_Plan_zh.md)

> **测量口径要点**：
> ① 切换/计算用 `KOALA_THREADS=1` 单 P ↔ Go `GOMAXPROCS(1)`，公平对比。
> ② 内存/数量/创建用 `KOALA_THREADS=2`：`THREADS=1` 时无 worker M（`kl_m_start(n)` 只起 n−1 个），`time.sleep` 阻塞唯一的 M，G 在 cancel 前从未运行，测到的是「已 spawn 未运行」的足迹；真 parked 需 ≥2 个 M。Go 的 sleep 走 timer 不阻塞 P，`GOMAXPROCS(1)` 即真 park。
> ③ 内存同时报 **RSS 与页表（VmPTE）**：Koala 固定大栈预留使页表成为每 G 开销的大头，只比 RSS 会低估差距。

---

## 1. 结论速览

| 维度 | Koala (release JIT) | Go | 结论 |
|---|---|---|---|
| **切换时间** | ≈ 69.9 ns/switch | ≈ 69 ns/switch | ≈ 平手 |
| **单协程内存（RSS）** | ≈ 4.57 KB/task | ≈ 2.68 KB/goroutine | Go 约 1.7× 更省 |
| **单协程总内存（RSS+页表）** | ≈ 9.6 KB/task | ≈ 2.7 KB/goroutine | Go 约 3.6× 更省 |
| **最大协程数** | ≥ 150 万（物理内存限，不再受 map_count 限） | ≥ 400 万（10.7 GB） | Go 数量上限高 |
| **创建吞吐（纯 spawn）** | ≈ 24.5 万/s（稳态复用 ≈ 60 万/s） | ≈ 56–61 万/s | Go 约 2.5×（口径见 §6） |
| **递归/分支计算** | fib/ack 胜 Go（1.23× / 2.27×） | tak 胜 Koala（1.40×） | 互有胜负 |
| **纯循环** | ≈ 平手 | ≈ 平手 | 相当 |
| **原生/runtime 负载** | alloc 慢 1.75×（span 后，旧 2.62×）；map_ops 慢 1.14× / map_fill 略胜（1.04×），map_del 反超 1.12×；str_concat ≈平手 | 胜 | Go 领先（alloc 经 span 收敛、map 经 dictmap 收敛，见 §13/§14） |

**一句话**：栈模型优化（#140/#141/#142）后切换与 Go 平手、真 parked RSS 差距维持 1.7×，但固定栈预留的页表使总内存仍差 3.6×；创建纯 spawn 慢约 2.5×（旧「5–6×」系口径不对等，见 §6）；JIT 全优化在 fib/ack 胜 Go，纯循环平手，tak 与 alloc Go 胜；map 差距经 dictmap（M2）由 2.8× 收至 1.31×、map_del 已反超 1.37×，str_concat 经 S1 零拷贝后 Koala 反超（本次 1.60×）。

> **2026-12-23 刷新（§16）**：启用 CMS 并发 GC（`KOALA_GC_MODE=cms`，opt-in）后，GC 主导负载大幅收敛——alloc_obj 单 P 对 Go 由落后转**反超 1.32×**、alloc_mt P=8 **追平 Go**（stw 落后 1.75×）、GC 停顿降 ~100×（70.9ms→0.7ms）；map 系/纯计算无回归。str_concat 现慢 2× 已归因大块路径锁护送（可修错配，判别实验改 span 路径后 cms 反超 stw 1.25×），见 §16.4。

---

## 2. 调度模型差异（公平性基础）

| | Koala | Go |
|---|---|---|
| 模型 | **M:N**（work-stealing；切换/计算单 P，内存 `KOALA_THREADS=2`，见页首口径） | GMP，`GOMAXPROCS(1)` |
| 让出原语 | `co.yield_now()`（Fiber → Scheduler） | `runtime.Gosched()`（g → runq） |
| 栈 | task：C 栈 512K + VM 栈 2M 槽，`MADV_GUARD_INSTALL` guard；main G 独享 8M C 栈（#141）；C/VM 共享边界页（#142） | 可增长，初始 2 KB |
| 抢占 | 协作式（函数序言栈检查） | 协作 + 异步抢占 |

> 单 P 协作式对比公平。Koala 现为 M:N（含 work-stealing deque），即便单 P，其调度路径也比简单 FIFO 重，故切换开销高于早期 N:1 原型（旧报告 ≈ 27 ns 已不适用）。

---

## 3. 切换时间（`co_switch.kl`，N = 2,000,000）

每次迭代两个协程各 `yield_now` 一次，`switches = 2N ≈ 4,000,003`。`ns/switch = elapsed_ns / switches`（程序内 `time.monotonic` 计时，排除编译/启动）。

| 实现 | elapsed（中位） | ns/switch（中位） |
|---|---|---|
| **Koala release JIT** | ≈ 279.5 ms | **≈ 69.9 ns** |
| **Go AOT** | ≈ 279.4 ms | **≈ 69 ns** |

> 5 次：Koala 70.6/67.8/69.4/69.9/71.1；Go 72/69/69/75/68。

### 3.1 分析
- 两者同为「保存寄存器 → 入队 → 取下一就绪 → 恢复寄存器」量级，**≈ 平手**（Koala 69.9 vs Go 69，1.01×，噪声内）。
- Koala 切换走汇编 swap + M:N 调度器（work-stealing deque 入队/出队），单 P 下与 Go 的 per-P runq 相当。
- 旧 N:1 原型 ≈ 27 ns 的「2.5× 快」结论在 M:N 下**不再成立**。

---

## 4. 内存占用（`co_idle.kl`，N 个**真 parked** 协程）

峰值采样 `/proc/<pid>/status`（VmRSS / VmPTE，含 runtime 基线），Koala `KOALA_THREADS=2 KOALA_GC_PARK=1e9`（真 park + 禁 park GC，见页首口径②）；Go `GOMAXPROCS(1)`。

| 协程数 | Koala RSS | Koala 页表 | Go RSS |
|---|---|---|---|
| 10 万 | ≈ 462 MB | ≈ 489 MB | ≈ 270 MB |
| 50 万 | ≈ 2.30 GB | ≈ 2.39 GB | — |
| 100 万 | ≈ 4.57 GB | ≈ 5.01 GB | ≈ 2.68 GB |
| 150 万 | ≈ 6.88 GB | ≈ 7.52 GB | — |
| 400 万 | — | — | ≈ 10.68 GB |

**增量（斜率，10 万→100 万）**：Koala RSS ≈ **4.57 KB/task** + 页表 ≈ **5.01 KB/task** ≈ **9.6 KB/task**；Go ≈ **2.68 KB/goroutine**（页表可忽略，100 万 g 仅 5.4 MB）。RSS 口径 Go 约 **1.7×** 更省；**总内存口径 Go 约 3.6× 更省**。

### 4.1 分析
- Koala 每真 parked G 的 RSS ≈ 4.57 KB：**1 个物理页**（C park 链与首批 VM 局部量共享边界页，#142）+ ~0.5 KB 堆（Task/KoalaState/调度节点）。
- **页表 ≈ 5 KB/G 是总内存的大头**：512K C 栈 + 2M VM 栈的地址预留，guard 与栈顶跨 2MB 窗口各占一个页表页；#141 已把它从 8M 栈的 ~8 KB/G 降到 ~5 KB/G。
- Go 可增长栈初始 2 KB，parked g 仅触少量页；栈来自集中的 stack span，页表开销可忽略。
- 旧报告「4.58 KB/task」是 THREADS=1 下「已 spawn 未运行」G 的足迹，数值巧合接近但口径不同（见页首②与 issue #142）。

---

## 5. 最大协程数（上限探测）

| 实现 | 最大协程数 | 限制因素 |
|---|---|---|
| **Koala guard-on** | ≥ 150 万（RSS 6.88 + 页表 7.52 ≈ 14.4 GB，未推到 OOM） | 物理内存（RSS + 页表 ≈ 9.6 KB/G） |
| **Go** | ≥ 400 万（10.68 GB，未推到 OOM） | 物理内存 |

### 5.1 分析
- #140 后 guard 用 `MADV_GUARD_INSTALL`，不再拆分 VMA：100 万 G 仅 ~70 个 VMA，**旧「guard-on 受 map_count 限 ≈ 52 万」已失效**，guard-on/off 上限一致。
- 本机桌面进程占 ~10 GB，可用 19 GB，150 万为安全探测规模（未推到 OOM）；按 9.6 KB/G 估算，31 GB 整机约可容 300 万。
- Go 每 g 总内存 ≈ 2.7 KB，同等物理内存下数量上限约高 **3.6×**。

---

## 6. 创建吞吐（`co_idle.kl`，双口径）

> **口径修正（issue #143，2026-12-08）**：旧表用 `N/(墙钟−sleep)`，让 Koala 承担 park/唤醒/退出回收，而 Go 的 `co_idle.go` 在 sleep 后直接退出、**弃置 parked goroutine 不回收**——两侧不对等。现以程序内计时的**纯 spawn** 为准，全生命周期数字仅作参考。

**纯 spawn**（spawn 循环内 `time.monotonic` 计时，10 万 G，3 次中位）：

| 口径 | Koala | Go | 对比 |
|---|---|---|---|
| 纯 spawn（THREADS=2，全部 G 存活） | 4.1 µs/G ≈ **24.5 万/s** | ≈ 56–61 万/s | **Go ≈ 2.5×** |
| 纯 spawn（THREADS=1，无 worker） | 3.3 µs/G ≈ 30 万/s | — | — |
| 稳态串行 spawn-join（单 M，池复用） | 1.65 µs/G ≈ **60 万/s** | — | 与 Go 相当 |

**全生命周期参考**（旧口径 `N/(墙钟−sleep)`，含 park/唤醒/回收；Go 侧不含回收，**不可直接比**）：

| 协程数 | Koala | Go（不含回收） |
|---|---|---|
| 10 万 | ≈ 7.9 万/s | ≈ 24 万/s |
| 50 万 | ≈ 10.1 万/s | — |
| 100 万 | ≈ 9.9 万/s | ≈ 61 万/s |
| 150 万 | ≈ 10.5 万/s | — |
| 400 万 | — | ≈ 56 万/s |

> 纯 spawn 的 2.5× 差距主要来自逐 G mmap+guard（≈1.5 µs）与 wakep futex（≈0.8 µs）；Go 栈来自 per-P 缓存，创建无 syscall。每 G 成本拆解与优化候选（池跨 P 平衡、wakep 节流、回收部分清零等，已量化、**暂不实施**）见 issue #143。

---

## 7. 公平性说明

- **单 P 对齐**：切换/计算 Koala `KOALA_THREADS=1` ↔ Go `GOMAXPROCS(1)`，均单核协作式，排除多核调度差异。
- **内存项 THREADS=2 的说明**：Koala 的 `time.sleep` 是阻塞 syscall，单 M 时 G 从未运行（页首②），必须 ≥2 个 M 才能测真 parked；Go 的 sleep 走 timer 不占 P。额外 worker M 主要承担 park，spawn 主路径仍在 main M，但创建速率可能略受益于双 M，故仍按**下界**口径解读。
- **退出语义差异**：Go main 返回即退出（弃置 parked g，不付回收成本）；Koala 等所有 G 结束才退出（「process does not end while a G is alive」）。涉及退出段的对比须注明口径（§6）。
- **仅 release JIT**：Koala 取 release 构建 + JIT（计算基准开全优化），代表其生产最佳模式；不与 debug/解释器混比。
- **计时口径**：切换用程序内 `time.monotonic`（排除编译/启动）；计算用墙钟中位扣 noop 基线（§11）；内存用峰值 VmRSS/VmPTE 采样。
- **栈模型差异**：Koala task 固定预留 512K C 栈 + 2M VM 栈槽（按需触页）vs Go 2 KB 可增长栈，是内存/上限差异的主因，属设计取舍而非优化不足。

---

## 8. 总结

1. **切换 ≈ 平手**：Koala ≈ 69.9 ns vs Go ≈ 69 ns（1.01×，噪声内），旧「2.5× 快」不再成立。
2. **内存/数量/创建 Go 领先**：RSS 口径 Go 省 1.7×（4.57 vs 2.68 KB/G）；计入页表后总内存 Go 省 3.6×（9.6 vs 2.7 KB/G），数量上限同比例更高；创建纯 spawn 快约 2.5×（稳态复用路径 Koala 与 Go 相当，见 §6）。
3. **计算互有胜负**：JIT 全优化下 fib（1.23×）/ack（2.27×）Koala 胜，tak Go 胜（1.40×），纯循环平手。
4. **原生/runtime 负载 Go 领先（alloc 经 span 收敛、map 经 dictmap 收敛，str_concat/map_del 互有胜负）**：GC span 分配器（Step 4，§14）使 alloc_obj 纯计算 173→111.6 ms（对 Go 2.62×→1.75×）、map_ops 163→120.9 ms（1.31×→1.14×），垃圾密集并发负载 ≥4P 反超 Go；alloc_list 走大块路径不变。M2 dictmap 使 map_ops 由 2.81× 收至 1.14×、map_fill/map_del Koala 略胜；str_concat 同口径同会话 ≈平手（§14.1，旧 1.60× 系 Go 慢会话）。
5. **取舍与后续杠杆**：Koala 固定栈 + M:N 利于确定性切换与简单实现，代价是页表预留与较重的创建路径；Go 可增长栈 + 成熟 runtime 利于海量轻量协程。Koala 侧后续杠杆：每 G ~0.5 KB 堆瘦身（slim KoalaState/CallFrame、slab）、页表（更小栈/大页）、创建路径轻量化。

---

## 9. 复现步骤

```bash
# 构建 release（Ninja）
cmake -G Ninja -B build/release -DCMAKE_BUILD_TYPE=release -DSKIP_TESTS=ON
cmake --build build/release --target koala_out koalac_out -j22

# 环境（std 库路径 + release 动态库前置，避免误载旧安装库）
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
K=$PWD/build/release/bin/koala

# §3 切换（单 P）
KOALA_THREADS=1 KOALA_CO_STATS=1 $K bench/co_switch.kl     # ns/switch = elapsed_ns / switches
go run bench/go/co_switch.go                               # 直接打印 ns_per_switch

# §4–6 内存/上限/创建（sed 改 N；真 parked 必须 THREADS>=2，见页首②）
sed 's/const N = 100000/const N = 1000000/' bench/co_idle.kl > /tmp/idle.kl
KOALA_THREADS=2 KOALA_GC_PARK=1000000000 KOALA_CO_STATS=1 $K /tmp/idle.kl &
# 在 sleep 期间以 0.3s 间隔采样 /proc/<pid>/status 的 VmRSS/VmPTE 峰值；
# 不要在 "parked" 打印后采样——那时 G 已在被唤醒、region 在回收。
go build -o /tmp/idle_go bench/go/co_idle.go && /tmp/idle_go   # 同样采样峰值 RSS

# §11–12 计算（预编译隔离编译开销，release JIT 全优化）
$K -c --domtree --unroll --recursive-self-inline -o /tmp/fib.klc bench/fib.kl
$K /tmp/fib.klc                                            # 墙钟中位（5 次）扣 noop 基线
go build -o /tmp/fib_go bench/go/fib.go && /tmp/fib_go
```

> 计时取中位（JIT/Go 各 5 次，交错运行抑制漂移）；noop 基线 = 空 `main` 的 `.klc` / Go 二进制墙钟（本次 K 7 ms / G 5 ms，含 shell fork 开销）。必须用 `build/release/bin/koala` 且 `build/release/lib` 前置——PATH 上的安装副本与 `env.sh` 的 `~/.local/lib` 可能是旧库。

---

## 10. 局限与口径

- **单机刷新**：22 核 / 31 GB 本机（桌面进程占 ~10 GB），中位数抑制抖动；绝对值随机器/负载变化。
- **noop 基线**：本次 Koala ≈ 7 ms、Go ≈ 4 ms（预编译 `.klc` + 热缓存；计时含 ~1–2 ms shell fork 开销）；纯计算 = 墙钟 − 基线，两侧同口径。§11 计算表为 2026-12-08 会话数据（基线 7/5 ms），不受 dictmap 影响，本次未重测。
- **§6 双口径**：纯 spawn 用程序内计时；全生命周期参考值含 park/唤醒/回收，且 Go 退出不回收 parked g，两侧不可直接比（issue #143）。
- **上限未推到 OOM**：Koala ≥ 150 万（受本机可用 19 GB 约束的安全规模）、Go ≥ 400 万均为「已成功且仍有余量」，非真实极限。
- **内存为峰值采样**：0.3 s 间隔采 VmRSS/VmPTE，可能略低估瞬时峰值；100 万 G 的每 region 驻留页数已用 pagemap 交叉验证（issue #142）。
- **切换/计算仅单 P**：`KOALA_THREADS=1` 公平对比；多 P work-stealing 扩展性未测。内存项 THREADS=2 的公平性说明见 §7。
- **仅 release JIT**：不含 debug/解释器；计算基准开全优化（`--domtree --unroll --recursive-self-inline`）。
- **基准规模固定**：fib(40)、ack(3,10)、tak(32,16,8)、loop-sum/sum 1e8、alloc_list 2M、alloc_obj/map_ops/map_fill/map_del 1M、str_concat 20000。

---

## 11. JIT 计算基准（Koala release JIT vs Go AOT）

### 11.1 方法
`koala -c --domtree --unroll --recursive-self-inline -o x.klc bench/x.kl` 预编译隔离编译开销，运行 `.klc`（JIT 开）；墙钟中位（5 次，K/G 交错）扣 noop 基线（Koala 7 ms / Go 5 ms）得**纯计算**。Go 为 `go build` AOT 二进制。

### 11.2 结果（纯计算，ms）

| 基准 | Koala release JIT | Go AOT | 对比 |
|---|---|---|---|
| fib(40) | 288 | 355 | **Koala 1.23×** |
| ack(3,10) | 86 | 195 | **Koala 2.27×** |
| tak(32,16,8) | 73 | 52 | **Go 1.40×** |
| loop-sum 1e8 | 24 | 26 | ≈ 平手 |
| sum 1e8 | 28 | 27 | ≈ 平手 |

> 原始墙钟（含启动，ms，中位）：fib K295 / Go360；ack K93 / Go200；tak K80 / Go57；loop-sum K31 / Go31；sum K35 / Go32。

### 11.3 正确性（Koala 与 Go 输出逐位一致）

| 基准 | 输出 |
|---|---|
| fib | 102334155 |
| ack | 8189 |
| tak | 9 |
| loop-sum / sum | 5000000050000000 |

### 11.4 分析
- **fib / ack（递归 + 分支）**：Koala JIT 胜（1.23× / 2.27×）。递归自内联 + 支配树 + 展开使热递归路径接近原生。
- **tak（三分支递归）**：Go 胜 1.40×；其分支结构 Go AOT 编译更优，Koala JIT 收益有限。
- **loop-sum / sum（纯循环）**：≈ 平手；JIT 与 AOT 都生成紧循环，差异在噪声内。
- 全优化对纯循环增益最大（解释器 → JIT 可达 10×+），对递归次之；本表仅列 release JIT 终态。

---

## 12. Go 主场基准（runtime / 分配 / GC 主导）

### 12.1 方法
同 §11（预编译 `.klc`，release JIT 全优化，墙钟中位扣 noop 基线）。这类负载由 runtime 分配/哈希/字符串操作主导，JIT 收益甚微。本次重测（2026-12-09 第二次，11 轮 K/G 交替取中位）noop 基线 Koala 7 ms / Go 5 ms。

### 12.2 结果（纯计算，ms）

> 本表为**含 S1/M1/M2（dictmap）优化的当前基线**（2026-12-09 第二次重测；代码树另含 slot 调用内联（`abstract.h`，原 `slotcalls.h`）与 `kl_typeof` 内联，二者同会话受控 A/B 墙钟增益 ≈0，见表下会话漂移注）；优化前数据与受控 A/B 过程见 §13。默认列 fast-exit 关闭；**+fast-exit 列**为开启后的纯计算估值（口径见表下注，§13.6）。**本表保留为 GC span 前基线；2026-12-11 span 分配器进一步降低 alloc_obj/map_ops，见 §14。**

| 基准 | Koala release JIT | Koala +fast-exit | Go AOT | 对比（默认） |
|---|---|---|---|---|
| alloc_list 2M | 63 | 59（Go 2.27×） | 26 | **Go 2.42×** |
| alloc_obj 1M | 173 | 143（Go 2.17×） | 66 | **Go 2.62×** |
| map_ops 1M | 163 | 148（Go 1.19×） | 124 | **Go 1.31×** |
| map_fill 1M | 89 | 89（Go 1.02×） | 87 | **Go 1.02×** |
| map_del 1M | 131 | 131（Koala 1.37×） | 179 | **Koala 1.37×** |
| str_concat 20000 | 15 | 15（Koala 1.60×） | 24 | **Koala 1.60×** |

> **+fast-exit 列口径**：默认列 − 退出段节省。节省取自同会话 off/on 配对 A/B（issue-153 随机轮序 12 轮：alloc_obj −30 ms、map_ops −15 ms、map_fill/map_del ≈0；2026-12-09 补充 5 轮随机：alloc_list −4 ms、str_concat ≈0）。退出段工作量与机器会话无关（minor fault 两侧逐轮一致，运行期相同），故可叠加到默认基线；±5 ms 内差异视为噪声。增益 ∝ 退出时 GC 对象数而非 dict 体积（§13.6）。

> 原始墙钟（ms，中位）：alloc_list K70 / Go31；alloc_obj K180 / Go71；map_ops K170 / Go129；map_fill K96 / Go92；map_del K138 / Go184；str_concat K22 / Go29。

> **会话漂移注**：与上次重测（map_ops Go 1.55× 等）相比，本次比值变化主要来自机器会话漂移——Go 同会话也变快（map_ops 139→124、map_del 218→179 ms）。slot/`kl_typeof` 内联的同会话受控 A/B（hyperfine 20–30 轮交错）**墙钟无可测增益**（callgrind Ir：slot 内联 −7~8%、`kl_typeof` 内联 −1.3~1.6%）；跨会话绝对值与比值变化不可归因于代码改动。

### 12.3 正确性（Koala 与 Go 输出逐位一致）

| 基准 | 输出 |
|---|---|
| alloc_list | 1999999000000 |
| alloc_obj / map_ops | 499999500000 |
| map_fill | 1000000 |
| map_del | 0 |
| str_concat | 20000 |

### 12.4 分析
- 分配/哈希由 **runtime 与 GC** 主导，JIT 几乎不增益（≈ 解释器）；alloc 系 Go 仍领先 **2.4–2.6×**。
- **map 系经 M2（dictmap）大幅收敛**：map_ops 2.81× → **1.31×**，map_fill **1.02×** 基本平手，map_del Koala **反超 1.37×**（issue-145 配对 A/B 为 178 vs Go 207 ms，同向）。剩余差距主要在 megamorphic `kl_call_cfunc` 分发误预测与 int-key hash 的完整槽位分发（issue-145 候选 b），非表结构本身。
- `alloc_obj` Koala ≈ 173 ms（span 前）：GC 对象分配路径仍重，是 A1/A2（GC 单 P 快路径）的目标——**已由 Step 4 span+bump 实施**，纯计算降至 ~111.6 ms（§14.1）；`--fast-exit` 可再降（默认关闭，见 §13.6）。
- `str_concat` **S1 零拷贝后 Koala 15 ms vs Go 24 ms，反超 1.60×**（优化前 105 ms，Go 4.17×，见 §13.1；历史重测 1.39–1.50×，会话噪声）。仍是 O(N²) 拷贝（不可变串语义），更大 N 下优势可能变化；进一步需可变缓冲/rope。

### 12.5 GC 行为（更新）
- `str_concat` N=50000（≈ 1.25 GB churn）：**Koala release JIT 成功**（rc=0，输出 50000），无 GC-max panic。
- 旧报告「Koala 触 GC 上限 panic、Go 自动回收」的缺口在**当前 koala-lang 不成立**（已具备分配触发 GC / 更高默认上限）。该节由「缺口」改为「已对齐」。

---

## 13. Runtime 热点优化（S1 / M1 / M2 / fast-exit）

> **历史记录 + 本次新增**：S1/M1 为两项经 callgrind 定位、受控 A/B 验证的 runtime 热点优化（仅改 `src/objects/`，零编译器影响）；当时（2026-12-06）§12.2 为优化前基线，下文保留优化前的对照数据与验证过程。M2（dictmap）与 fast-exit 于 2026-12-08 落地（issue-145），见 §13.5–13.6；§12.2 已是 2026-12-09 重测的优化后数字。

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

### 13.4 后续杠杆（2026-12-09 状态更新）
- **Level 2 单态槽 IC**：已实现并实测 ~1.0×（callgrind −5.76% / −2.9% Ir），收益不足**已回退**；primitive / A' 内建快路径亦回退（issue-145）。alloc_list 分发预测已完美，运行时优化无空间，仅编译期去虚化可行时投入（受泛型类型擦除所限）。
- **int-key 内联 hash**（issue-145 候选 b，低风险，墙钟估 ~10–15%）：dict 调用点绕过 `kl_call_slot` → `kl_call_cfunc` megamorphic 分发，是 map_ops 剩余 1.31× 差距的主要来源。
- **A1/A2**：GC 单 P 快路径、`gc_used_total` 一次计算；**alloc_obj 分级池 / bump 分配**（issue-149）——**已实施**（Step 4 页级 span+bump，纯计算 alloc_obj 1.55×、map_ops 1.35×，并发 ≥4P 反超 Go，见 §14）；madvise 回收亦已完成（`KOALA_GC_MALLOC` 开关后移除，一律 span 模式）。
- **S2**：bytes 用 malloc 替代 calloc；**hashset 迁移 dictmap**（暂缓）。
- **src/objects 其余 mm_alloc 分类**（暂缓）：hashset/linkedlist/listobj scratch 可改 malloc；strobj/bytesobj scratch 可复用 GC 缓冲；typeobj slots 须保持清零；modobj/funcobj 跨模块不动。

### 13.5 M2 — dict 紧凑开放寻址表（dictmap，2026-12-08 落地）
- **改动**：dict 专用 CPython compact 布局——稀疏 `int32` 索引表（`-1` 空 / `-2` tombstone）+ 稠密 append-only `DictMapEntry{hash,key,value}`；插入序由稠密数组天然保证，迭代器存稠密下标（realloc 安全）。`dictobj.c` 全量迁移（删除逐 entry malloc/free 的链式 hashmap），通用链式 hashmap 保留给其他使用者，**hashset 未动**。
- **效果**（配对 binary+lib A/B，hyperfine 12 轮）：`map_fill` 212.3 → **106.7 ms（1.99×）**、`map_ops` 368.2 → **201.0 ms（1.83×）**；对 Go 差距 map_ops 由 2.7× 收至 1.48×、map_fill 1.06×。本次 §12 重测（中位口径，2026-12-09 第二次）：map_ops Go 1.31×、map_fill 1.02×、map_del Koala 1.37×，方向一致。
- **Review 修复**：缩容滞后带 `[size/6, size/4)` 内每删一次全表重建（O(n²)）→ 仅当新表严格更小才 resize；equal 回调重入使缓存槽位失效 → version 计数 + 整体重查；迭代器越界防御。新增 `map_del` 基准守护缩容回归（A/B 178 ms vs Go 207 ms）。
- **正确性**：`test_ut_dict_compact.kl` 14 例（解释器 / 强制 JIT / ASan 全过）；map_ops/map_fill/map_del 输出与 Go 逐位一致。
- **剩余瓶颈**：megamorphic 分发误预测 + int-key hash 槽位分发（候选 b），非表结构本身。

### 13.6 fast-exit — 退出跳过逐对象释放（可选开关，默认关闭）
- **机制**：`--fast-exit` / `KOALA_FAST_EXIT=1`（CLI > env，**所有构建默认关闭**）：`koala_finalize` 改调新拆出的 `gc_stop()`（停 GC 线程 + safepoint，保留堆），跳过逐对象 `_free` 钩子与纯内存清理，由 OS 回收；已逐一核对无钩子负责 flush，`sys.exit` 本就直接 libc `exit()`，不受影响。
- **效果**（配对 A/B，12 轮中位减 noop）：`alloc_obj` 180.3 → 157.6 ms（**1.144×**）、`map_ops` 1.027–1.071×；callgrind `koala_finalize` 235M → 264K Ir。
- **复测注记**（2026-12-09，issue-153 已结案）：随机轮序 12 轮 A/B 确认 fast 路径**不慢于** full：alloc_obj 1.20×、map_ops 1.07×、map_fill/map_del ≈1.0×（dict 大块数组释放本就便宜，增益随 GC 对象数而非 dict 体积；callgrind map_fill 总 Ir 仅 −0.23%）。早前固定 off/on 交替会话中 map_fill/map_del「on 更慢」为**轮序相关测量偏置**，非代码回退。新增 `test_fast_exit.kl` 守护四配置（默认 / CLI / env / JIT=0+CLI）输出一致。
- **口径说明**：§12.2 为默认（关闭）口径，不含 fast-exit 增益；issue-146（BufWriter 退出不 flush）为既有问题，fast/full 两路径同样受影响，与本改动无关。

---

## 14. GC span 分配器性能（Step 4，2026-12-11）

> P-local span 分配器（mcache → mcentral → mheap，见 [`koala_gc_alloc.md`](./koala_gc_alloc.md)）落地后刷新。基线 base = 旧 calloc 方案（`git archive HEAD` 导出，GCLocal 逐块 calloc/free）。
> **口径**：§14.1 沿用 §12 纯计算口径（预编译 `.klc` + `--domtree --unroll --recursive-self-inline --strip-lineinfo` + 扣 noop，本会话 noop Koala 2.6 ms / Go 0.9 ms，hyperfine `-N` 无 shell fork，故低于 §12 的 7/5 ms）；§14.2 并发用 hyperfine **全程墙钟均值**（含启动/编译，`--warmup 2 --min-runs 6`），单列注明。22 核机器，输出逐项校验一致。
> **会话漂移**：跨会话绝对值不可直接比（§12.2 会话漂移注）；本次 Go 普遍比 §12.2 快（alloc_list 26→19.2、str_concat 24→14.4、map_del 179→150.4），比值变化须区分「span 收益」与「Go 会话漂移」。

### 14.1 单线程主基准（纯计算，ms，`KOALA_THREADS=1` / `GOMAXPROCS=1`）

| bench | 旧 calloc（§12.2） | span（本次） | Go（本次） | 旧差距 | 新差距 |
|---|---|---|---|---|---|
| alloc_obj 1M | 173 | **111.6** | 63.7 | Go 2.62× | **Go 1.75×** |
| alloc_list 2M | 63 | 62.6 | 19.2 | Go 2.42× | Go 3.26× |
| map_ops 1M | 163 | **120.9** | 106.1 | Go 1.31× | **Go 1.14×** |
| map_fill 1M | 89 | 83.5 | 87.0 | Go 1.02× | Koala 1.04× |
| map_del 1M | 131 | 134.2 | 150.4 | Koala 1.37× | Koala 1.12× |
| str_concat 20000 | 15 | 14.3 | 14.4 | Koala 1.60× | **≈平手 0.99×** |

- **span 真实收益（同口径可归因）**：alloc_obj 纯计算 173 → **111.6 ms（1.55×）**，对 Go 差距 2.62× → **1.75×**；map_ops 163 → **120.9 ms（1.35×）**，对 Go 1.31× → **1.14×**。bump 页内顺序分配消除冷内存写缺失 + 按 span 清扫省去逐块 free。
- **alloc_list 不变**（62.6 ≈ 63）：走大块 realloc 路径，span 未触及；本次差距拉大到 3.26× 主因 Go 变快（26→19.2），非 koala 变慢。
- **str_concat“翻转”澄清**：§12.2 记 Koala 胜 1.60× 源于那次 Go 测到 24 ms（慢会话）；本次 Go 仅 14.4 ms，同口径同会话 span 14.3 vs Go 14.4 ≈ **平手**。若改用全程墙钟（含 Koala 源码编译 ~3 ms + noop）则会显示 Go 略胜——皆口径/会话产物，真实为平手。
- map_fill/map_del 本次 Koala 略胜（1.04×/1.12×），方向与 §12.2 一致（map_del Koala 胜），幅度随会话漂移。

### 14.2 多 mutator 并发分配（`bench/alloc_mt.kl` vs `bench/go/alloc_mt.go`，全程墙钟均值）

K=8 任务 × N=500000 = 400 万**短命堆对象**（垃圾密集、无保留），总工作量恒定。koala `co.spawn` + `KOALA_THREADS`，Go goroutine + `GOMAXPROCS`；Go 用每 goroutine 全局 sink 槽强制 `&Point` 逃逸到堆（否则逃逸分析栈分配，无 GC 压力）。两侧输出确定性 `1000012000000`。**此表为全程墙钟口径，与 §14.1 纯计算不可直接比。**

| threads | base(calloc) | span | go | span/base | span/go |
|---|---|---|---|---|---|
| 1 | 315.8 | 75.4 | 57.7 | 0.24×（4.2×）| 1.31（go 胜）|
| 2 | 452.1 | 63.8 | 53.9 | 0.14×（7.1×）| 1.18（go 胜）|
| 4 | 483.0 | 52.2 | 56.3 | 0.11×（9.3×）| **0.93（koala 胜）**|
| 8 | 460.6 | 48.8 | 58.5 | 0.11×（9.4×）| **0.83（koala 胜 1.20×）**|

- **base 负扩展**（315→452→483 ms）：旧路径每次分配拿 per-P 锁、周期性 `gc_used_total()` 全 P 原子扫描、清扫逐块 free，并发争用随 P 数放大。
- **span 正扩展**（75.4→63.8→52.2→48.8 ms）：per-P bump 快路径无锁无原子，refill 才结算。
- **对 Go**：单线程 Go 仍快（1.31×）；**≥4 线程 koala span 反超**，8 线程领先约 1.20×。Go 随 GOMAXPROCS 基本持平甚至略升（57.7→53.9→56.3→58.5），高分配速率触发并发 GC + mutator assist 抑制吞吐。
- 口径提醒：垃圾密集合成负载对 span 复用最有利；保留型 alloc_obj Go 仍占优。span 并行加速比本身有限（8 线程约 1.5×），瓶颈在全局 GC STW 停顿与内存带宽。

### 14.3 结论

span+bump 实测收益**显著高于** issue-149 第 3 步当时 ~1.15–1.3× 的重估：纯计算 alloc_obj 1.55×、map_ops 1.35×，垃圾密集并发 4–10× 且扩展性由负转正，并发 ≥4P 反超 Go。重估偏低因只算逐对象分配指令开销，漏掉 bump 页内局部性与按 span 清扫省去的逐块 free。后续杠杆仍是 GC STW 停顿（issue-149/145）。issue-149 第 3 步据此标记已实施，madvise 回收已完成，见 koala_gc_alloc.md §12 步骤 5（`KOALA_GC_MALLOC` 开关后移除，一律 span 模式）。

---

## 15. NOSCAN + 透明大页（2026-12-17）

> 本节为**新增刷新**，§14 数据原样保留作为对照基线。改动内容（1.patch，4 文件）：
> ① `TP_FLAGS_NOSCAN`（`object.h`）：加载模块时，若类为新建（非 `@native`）且全部字段的 mangled 类型均为单字母标量（`cCsSiIjJhfdbz`，排除 `u`/`o`/`T`/复合类型），置位该 flag；`gc_mark` 对此类实例**直接标黑，不入 gray 队列、不扫描**（`gc.c`）。Koala 类均 final 无继承，`cls->fields` 即实例全部字段，判定完备。
> ② arena 透明大页（`gcspan.c`）：`arena_new` 对 4MB 对齐 arena 做 `madvise(MADV_HUGEPAGE)`，小对象缺页按 2MB 而非 4KB 计；配合已有的大块路径（`gc_alloc_block` ≥2MB `calloc` 后 `madvise`），两条分配路径全覆盖。
> ③ `OB_TYPE` 宏加 `(Object *)` 强转，使 `gc_mark(void *)` 可直接取类型。
> 回归：debug / asan / release 全量通过（lit 699/699，ctest 全绿）。

### 15.1 口径

沿用 §14.1：release JIT，预编译 `.klc`（`--domtree --unroll --recursive-self-inline --strip-lineinfo`），`KOALA_THREADS=1` ↔ `GOMAXPROCS=1`，hyperfine `-N --warmup 3 --min-runs 10` 同一调用内 koala/go 交错，扣 noop 基线（本会话 Koala 4 ms / Go 3 ms）。输出与 Go 逐位一致（§12.3 预期值）。

**归因说明**：本次仅测补丁后（未做同会话 before/after A/B）；以 **Go 侧跨会话稳定性**作漂移对照——本会话 Go 与 §14.1 会话高度吻合（63.7↔63、19.2↔20、106.1↔109、87.0↔81、150.4↔163、14.4↔14），故 Koala 侧变化大概率可归因于代码改动，但严格归因仍需配对 A/B。

### 15.2 结果（纯计算，ms）

| bench | span 基线（§14.1） | NOSCAN+THP（本次） | Go（本次） | 本次对比 | Koala 提速（vs §14.1） |
|---|---|---|---|---|---|
| alloc_obj 1M | 111.6 | **63** | 63 | **≈平手 1.00×**（旧 Go 1.75×） | **1.77×** |
| alloc_list 2M | 62.6 | **51** | 20 | Go 2.55×（旧 3.26×） | 1.23× |
| map_ops 1M | 120.9 | 133 | 109 | Go 1.22×（旧 1.14×） | 0.91×（略慢，见下注） |
| map_fill 1M | 83.5 | 85 | 81 | Go 1.05×（旧 Koala 1.04×） | ≈持平 |
| map_del 1M | 134.2 | 123 | 163 | **Koala 1.33×**（旧 1.12×） | 1.09× |
| str_concat 20000 | 14.3 | 14 | 14 | ≈平手 | ≈持平 |

> 原始墙钟均值（ms，含启动，未扣 noop）：noop K4 / Go3；alloc_obj K67 / Go66；alloc_list K55 / Go23；map_ops K137 / Go112；map_fill K89 / Go84；map_del K127 / Go166；str_concat K18 / Go17。

### 15.3 分析

- **alloc_obj 是 NOSCAN 的目标场景**：`Point` 仅两个 `int` 字段，1M 保留对象的标记从「入队 + 扫描 2 槽」变为「直接标黑」，叠加 arena THP 降缺页，纯计算 111.6 → 63 ms（**1.77×**），对 Go 由 1.75× 落后追至**平手**。
- **alloc_list 1.23× 提速**主要来自大块路径 THP（list backing 数组）；节点含引用字段不享受 NOSCAN，仍落后 Go 2.55×，剩余差距在标记扫描与写屏障。
- **map 系 / str_concat 基本不变**：瓶颈在哈希分发与拷贝，不在对象扫描，符合预期。map_ops 120.9 → 133（−10%）超出 ±5 ms 噪声带，但 Go 侧同会话也略慢（106.1→109），且 NOSCAN 不触及 dict 路径（entry 为 malloc，非 GC 对象）；暂记为会话/布局波动，待后续 A/B 复核。
- **统计口径变化**：NOSCAN 对象不再计入 `gc.stats.last.scanned`，依赖该计数的测试/分析需注意。
- 后续杠杆不变：GC STW 停顿（issue-149/145）、引用密集负载的扫描/写屏障成本。

### 15.4 复现

```bash
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
K=$PWD/build/release/bin/koala
OPTS="--domtree --unroll --recursive-self-inline --strip-lineinfo"
$K -c $OPTS -o /tmp/alloc_obj.klc bench/alloc_obj.kl
go build -o /tmp/alloc_obj_go bench/go/alloc_obj.go
hyperfine -N --warmup 3 --min-runs 10 \
    "env KOALA_THREADS=1 KOALA_JIT=1 $K /tmp/alloc_obj.klc" \
    "env GOMAXPROCS=1 /tmp/alloc_obj_go"
# noop 基线：空 main 的 .klc / Go 二进制，同参数测量后从均值中扣除
```

---

## 16. CMS 并发 GC 收益实测（2026-12-23）

> 背景：gh-146（CMS 并发 GC）已结案、旧 `gc.c` 退役，cms 为 opt-in（`KOALA_GC_MODE=cms`，默认仍 stw）；全类型验收放开与快照默认值翻转待拍板（gh-152）。本节为拍板前的收益实证：同会话 **stw / cms / Go 三方交错 A/B**。
> **口径**：release JIT 全优化预编译 `.klc`（`--domtree --unroll --recursive-self-inline --strip-lineinfo`），hyperfine `-N` 同一调用内三方交替（控制漂移），单 P 基准 `--warmup 3 --min-runs 10`、alloc_mt `--warmup 2 --min-runs 10`；Go 1.26.8 AOT，`GOMAXPROCS` 对齐 `KOALA_THREADS`；22 核 / 31 GB（会话期桌面占用 ~14 GB）。noop 基线（ms）：stw 5.3 / cms 5.7 / Go 3.3。
> **跨会话警示**：本会话 stw 绝对值与 §14.2/§15.2 会话不可直接比（机器负载 + 触发模型重构后基线已变）；**同会话交错的 cms/stw 比值可归因**。
> **正确性**：7 基准输出 stw/cms/Go 三方逐位一致（§12.3 预期值 + alloc_mt 1000012000000）。
> 完整数据与归因留档：[`results-coperf-cms.md`](../test/test-bench/gc/results-coperf-cms.md)。

### 16.1 单 P 主基准（纯计算 ms，均值扣各模式 noop）

| bench | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| alloc_obj 1M | 89.2 | **49.5** | 65.2 | **1.80× 提速** | **Koala 1.32× 胜**（stw 为 Go 1.37× 胜） |
| alloc_list 2M | 48.6 | 46.4 | 21.3 | 1.05× ≈持平 | Go 2.18× |
| map_ops 1M | 198.9 | 192.1 | 116.0 | 1.04× ≈持平 | Go 1.66× |
| map_fill 1M | 124.6 | 112.4 | 85.0 | 1.11× 略胜 | Go 1.32× |
| map_del 1M | 190.0 | 183.3 | 177.4 | 1.04× ≈持平 | ≈平手 1.03× |
| str_concat 20000 | 14.1 | **28.2** | 15.8 | **2.00× 变慢**（gh-155 已修，见 §16.4.1） | Go 1.78× |

> 原始墙钟均值（ms，含启动）：alloc_obj 94.5/55.2/68.5；alloc_list 53.9/52.1/24.7；map_ops 204.2/197.8/119.3；map_fill 129.9/118.2/88.3；map_del 195.3/189.0/180.7；str_concat 19.4/33.9/19.1（顺序 stw/cms/Go）。

### 16.2 alloc_mt 垃圾密集并发（全程墙钟均值 ms，含启动；§14.2 口径）

| P | stw | cms | Go | cms/stw | cms vs Go |
|---|---|---|---|---|---|
| 1 | 153.8 | **82.4** | 63.2 | **1.87×** | Go 1.30× |
| 2 | 130.2 | **68.2** | 57.6 | **1.91×** | Go 1.18× |
| 4 | 108.5 | **70.8** | 60.0 | **1.53×** | Go 1.18× |
| 8 | 113.2 | **70.2** | 64.7 | **1.61×** | **≈平手 1.08×**（stw 为 Go 1.75×） |

cms 在 P≥2 后趋于 ~70 ms 平台（GC 线程/内存带宽为限），相对 stw 领先保持 1.5–1.9×；对 Go 从 stw 的 1.75× 落后收至 P=8 基本追平。

### 16.3 GC stats 归因（`KOALA_GC_DEBUG=stats`）

- **alloc_mt P=8**：stw **27 周期**、累计 GC **70.9 ms 全部停世界**（每周期停住全部 8 mutator）；cms **4 周期**、总停顿 **stw1 0.6 + stw2 0.1 = 0.7 ms**（~100×），~56 ms 并发清扫与 mutator 重叠。cms 周期少而大（并发清扫跟得上，触发节奏更稀）是 1.6× 的直接来源。
- **alloc_obj 单 P**：stw 6 周期 GC 累计 91.7 ms（≈其全部墙钟，保留集逐周期增大、标记清扫全停世界）；cms 4 周期 49.1 ms 且大部分并发重叠 → 1.80×。
- **str_concat 单 P**：stw 24 周期 GC 累计仅 1.2 ms、used 恒 ~200 KB（存活集 ~22 对象，stw 的最优情形）；cms 23 周期 GC 线程累计 22.8 ms、used 峰值 10.7 MB——见 §16.4。

> **单 P 路径差异（公平性注记）**：两模式单 P 回收路径确实不同——**stw 单 P 在调用线程内联回收**（`gc_collect`，gc_cms.c:2427：调用者即整个世界，直接 `_do_collect`，无 ticket、无 STW 握手）；**cms 单 P 仍走 GC 线程**（设计 §2.1，gc_cms.c:2423 注释明示 "cms always uses the GC thread (even single P)"；minor 触发经 `gc_cms_kick` 异步唤醒，显式 collect 走 ticket 等待；GC 线程在 `gc_init` 无条件创建）。实证：`strace -f` 下 cms 单 P alloc_obj 的 166 次 `sched_yield`（来自 `gc_co_sweep`）**全部出自非主线程 TID**（主线程仅写 stdout），即并发清扫确由 GC 线程在独立核执行。故单 P 对比是「模式 vs 模式」（各走各的生产路径），alloc_obj 1.80× 是 GC 线程与 mutator 跨核重叠 + 周期更少更大的兑现，不是同路径参数差。

**停顿时延矩阵（2026-12-23 补测，`KOALA_GC_DEBUG=stats` 每配置 3 轮取最坏；pause 口径：cms=stw1+stw2/周期，stw=整周期 elapsed；单位 ms）**

| bench | P | stw pause_max | cms pause_max | cms/stw | stw pause_sum/run | cms pause_sum/run |
|---|---|---|---|---|---|---|
| alloc_obj | 1 | 15.760 | **0.694** | **22.7× 优** | 37.36 | 0.83 |
| alloc_list | 1 | 3.054 | 2.489 | 1.2× 优 | 5.24 | 4.41 |
| map_ops | 1 | 2.267 | **6.045** ⚠️ | **0.37× 劣** | 5.03 | 12.14 |
| map_fill | 1 | 2.227 | **5.956** ⚠️ | 0.37× 劣 | 4.58 | 12.28 |
| map_del | 1 | 2.314 | **6.311** ⚠️ | 0.37× 劣 | 8.24 | 18.20 |
| str_concat | 1 | 0.334 | 0.086 | 3.9× 优 | 1.03 | 0.54 |
| str_span | 1 | 0.537 | 0.083 | 6.5× 优 | 5.42 | 0.52 |
| alloc_mt | 1 | 1.988 | 0.203 | 9.8× 优 | 55.64 | 0.71 |
| alloc_mt | 2 | 4.043 | 0.233 | 17.4× 优 | 64.44 | 0.51 |
| alloc_mt | 4 | 4.638 | 0.249 | 18.6× 优 | 66.30 | 0.40 |
| alloc_mt | 8 | 6.763 | **0.309** | **21.9× 优** | 66.09 | 0.53 |

> 全部输出逐位正确、f1/f2 回退全 0。**cms 最大停顿普遍低一个数量级**（alloc_obj 22.7×、alloc_mt P=8 21.9×，累计停顿 125×）；连吞吐回归的 str_concat 停顿也更低（3.9×）——cms 的第一收益是停顿延迟，与 §16.2 吞吐红利互为印证。

**⚠️ map 系例外（gh-153，根因已证实）**：cms pause_max 反劣 stw 2.7×（6.0 vs 2.3ms）。stw1 随堆线性增长（1.69→6.03ms，≈0.15ms/MB）而 roots 恒 ~0.005ms、stw2 恒 ~0.02ms → 时间花在 **STW-1 握手等待 mutator 到达安全点**：dict entries 翻倍 memcpy 是触发分配后紧跟的**无安全点轮询 C 段**（dictmap.c 增长分支：entries_alloc 触发 kick → memcpy → publish），GC 线程被迫等它跑完。gdb 实证：4 次大 memcpy（2.5/5/10/20MB，恰对应 4 个周期）时 GC 线程均阻塞在 `futex_wait(&gc.nstopped)`（rdi=gc+3080），mutator 栈 `__memcpy_avx ← dictmap_set ← _dict_insert`。stw 单 P 内联回收免疫（分配点同步停）；stw 多 P 原理同暴露。属安全点粒度缺口（时延缺陷、非正确性 bug）。**已修复（gh-153，2026-12-23）**：dictmap.c/listobj.c 扩容 memcpy/init/resize 分块（4096 条）+ 块间安全点轮询，未 publish 新块经 shadow-stack 挂根保证中途停安全。复测 map 系 cms pause_max 6.045/5.956/6.311 → **0.822/0.463/0.252ms**（≤1ms，由反劣 2.7× 转为反超 stw 3–9×），map_ops stw1 握手 6.03→0.06ms；吞吐持平、三套 gate 全绿。alloc_list 残差 ~2.2ms 在 stw2 remark（另题）。详见 [gh-153](../issues/done/issue-gh-153.md) 与 results-coperf-cms.md §3.2。

### 16.4 str_concat 回归归因与判别实验（可修错配，非 cms 本征）

**机制**（代码 + strace + taskset 实证）：

1. **字符串走大块路径**：`gc_alloc_bytes → gc_alloc_block`，`GC_SMALL_MAX=2048`；str_concat 串长 1..20000，>2KB 的 ~18000 次分配（≈99% churn 字节）每次 = calloc + **全局 gc.lock 挂 large_list**。大块路径本为「少量大对象」（list backing）设计，此负载把它变成高频小大块流。
2. **批量清扫锁护送（主因）**：`gc_co_sweep_large` 每批持 gc.lock 扫 ≤64 节点/取 ≤8 垃圾，放锁 free 后 `sched_yield()` 再来一批；CO_SWEEP 期 mutator 继续分配，每条 >2KB 串抢同一把锁 → futex 护送。strace：cms **16847 次 futex + 2203 次 sched_yield**，stw 仅 **6 次 futex、0 yield**（stw 清扫停世界，零争用）。
3. **浮动垃圾放大**：CO_MARK/CO_SWEEP 期新生块盖当前戳本轮跳过但留在 large_list，used 200KB→10.7MB、链表数千节点，每周期锁内按 64 节点/批重走 → 批数/yield/争用窗口线性放大。
4. **抢核为叠加因素**：taskset 单核 cms 70ms vs stw 10ms（7×）；22 核不限核仍 2×（锁护送与核数无关）；P=4 仍 1.39×（单 mutator 任务，护送依旧）。
5. **真单核对照（反证「单 P 不需要 cms」）**：taskset 单核下 alloc_obj stw 86.0 / cms **66.8ms（1.29× 仍胜）**、span churn 变体 stw 27.6 / cms **24.3ms（1.13× 仍胜）**——cms 单 P 收益不依赖跨核重叠：单核 alloc_obj cms 仅 **2 周期**（major=live-based 晚触发）vs stw **6 周期**早触发小堆全走，更少更大的周期 + take 式清扫 + 时间片交错已足够。注意 cms 相位计时为墙钟，单核下含 mutator 时间片，非串行成本。单核唯一灾难场景仍是大块路径（str_concat 7×）。

**判别实验**：同型 churn 负载改走 span 路径——50 轮 × 2000 次拼接（串长 ≤2000 ≤ GC_SMALL_MAX，总 churn 100MB，输出 100000 三方一致）：

| 变体 | stw | cms | Go | cms/stw |
|---|---|---|---|---|
| 原 str_concat（99% 大块路径） | 14.1 | 28.2 | 15.8 | 0.50×（慢 2×） |
| span 路径变体（同型 churn） | 30.6 | **24.5** | 16.2 | **1.25× 反超** |

> 口径注：原行为纯计算（扣 noop，§16.1），变体行为全程墙钟均值（含启动，未扣 noop）——**各行内部 cms/stw 比值同口径可比**，跨行绝对值不可比。变体周期数相同（14/14），cms used 恒 ~400KB 无浮垃圾膨胀。**结论：把串分配从大块路径挪回 span 路径，回归即消失并转为收益**——慢的是大块路径协议被高频小串打穿，不是并发 GC 本身。

**优化候选**（已实施，见 §16.4.1；原立 [gh-155](../issues/done/issue-gh-155.md)）：① bytes/串走 span 尺寸类（提高 GC_SMALL_MAX 或增类），消除每串 gc.lock；② 大块出生改 per-P 链/无锁挂接；③ 清扫批自适应 yield（仅争用时让出）。

### 16.4.1 gh-155 修复后复测（2026-12-24，str_concat cms≥stw）

**三处改动（①+②+③组合）**：① `GC_SMALL_MAX` 2048→**21760**、`GC_NUM_CLASSES` 32→**186**（`gcspan.c` 类循环 640..21760 step 128），串/bytes 落 per-P span 无锁快路径，消除每串 calloc+gc.lock；21760 是保持每 64KB span ≥3 槽的最大 128 对齐类（最坏尾部碎片 ~25%），186 类仍在 `sizeclass` 的 uint8_t 内，`gc_span_alloc_slot` 本就 memset 槽位故 nil 语义不变。② 常规大块出生改挂 P 私有 `MCache.large_births`（不抢 gc.lock，perm/root/无 P 线程仍走全局锁路径），`gc_flush_mcaches` 在每个 STW 点、任何堆遍历前归并进 `large_list`，5 处 STW 断言点补出生链空断言；`gc_co_sweep_large` 的 yield 稀释为每 8 批一次。③ **复测中发现的二次回归**：①把高 churn 串全挪进 span 后，小存活集⇒live-based trigger 极小⇒每周期 `MADV_DONTNEED` 空 span、复用再 fault，引发页错误风暴（madvise 1899 次、system 32–39ms、绝对时间反涨 stw 44 / cms 50ms）；把 `gc_post_collect` 空 span 保留 floor 由固定 4MB 改为 `max(4MB, max_size/16)`，1G 默认堆保留 64MB 热 span（madvise 1899→7），小堆（压力 512K–2M）维持 4MB 行为不变。

**残余差距诊断（②后①前）**：futex 栈聚合显示争用从 gc.lock 转移到 glibc malloc arena（GC 线程跨线程 free `_int_free` 1640 + mutator calloc `lll_lock_wait` 1278）；jemalloc 更差（75.6ms）、跳过 libc free 两模式均 ~78ms（非复用块页错误）⇒ ①消除 libc malloc 路径是正解。

**复测**（release JIT，hyperfine -w5 -r60，noop 6.3ms；**新会话，绝对值与 §16.1 不可跨会话比，同会话 cms/stw 比值可归因**）：

| 场景 | stw | cms | cms/stw |
|---|---|---|---|
| str_concat 单 P（墙钟） | 20.9±4.3 | **20.3±4.4** | **1.03× 反超** |
| str_concat 4P（墙钟） | 21.7±4.1 | **21.5±3.7** | 1.01× 反超 |

GC stats（cms 单 P）：22 周期、GC 线程累计 **2.43ms**（原 23.2→②6.8→①+③2.43）、单周期 0.081ms；strace futex **292**（原 16405）、yield 440（原 2166）、madvise 7；stw 绝对值未回归。**门槛**：7 基准 4P cms≡stw 逐位一致、三套 gate 全绿（lit 745/0/1、C 18/18·18/18·17/17、0 ASan）、压力 debug 0/90·asan 0/720（40 次）、基准矩阵停顿/吞吐无回归。详见 [issue-gh-155](../issues/done/issue-gh-155.md)「实施与验证」、`test/test-bench/gc/results-coperf-cms.md` §5。

### 16.4.2 GC 占用时间（2026-12-24，gh-155 后，`KOALA_GC_DEBUG=stats` 单次）

GC 占用分两个口径：**GC 累计 CPU 时间**（gc_ms = Σ 每周期 elapsed；cms 由 GC 线程并发执行、与 mutator 重叠，stw 全程阻塞 mutator）与 **mutator 被阻塞的停顿时间**（pause_ms：cms = Σ(stw1+stw2) 仅两次握手，stw = Σelapsed 整周期）。pause% = pause_ms / 进程墙钟。

单 P（P=1）：

| bench | 模式 | 周期 | GC累计 ms | 阻塞停顿 ms | pause_max ms | 墙钟 ms | 停顿占比 |
|---|---|---|---|---|---|---|---|
| alloc_obj | stw | 6 | 37.39 | 37.39 | 9.36 | 97.7 | **38.3%** |
| alloc_obj | cms | 4 | 36.20 | **4.52** | 2.51 | 79.3 | **5.7%** |
| alloc_list | stw | 5 | 4.23 | 4.23 | 1.94 | 58.7 | 7.2% |
| alloc_list | cms | 4 | 10.94 | 2.17 | 0.74 | 54.9 | 4.0% |
| map_ops | stw | 5 | 4.51 | 4.51 | 2.09 | 247.2 | 1.8% |
| map_ops | cms | 4 | 11.57 | **0.57** | 0.23 | 249.0 | **0.2%** |
| map_fill | stw | 5 | 4.48 | 4.48 | 2.28 | 123.5 | 3.6% |
| map_fill | cms | 4 | 10.24 | 0.52 | 0.15 | 134.3 | 0.4% |
| map_del | stw | 7 | 8.03 | 8.03 | 2.12 | 221.3 | 3.6% |
| map_del | cms | 5 | 20.84 | 2.71 | 1.28 | 238.4 | 1.1% |
| str_concat | stw | 24 | 0.67 | 0.67 | 0.13 | 17.5 | 3.8% |
| str_concat | cms | 23 | 2.56 | 0.55 | 0.06 | 19.2 | 2.9% |

alloc_mt 垃圾密集并发：

| P | 模式 | 周期 | GC累计 ms | 阻塞停顿 ms | pause_max ms | 墙钟 ms | 停顿占比 |
|---|---|---|---|---|---|---|---|
| 1 | stw | 31 | 54.45 | 54.45 | 2.95 | 128.7 | **42.3%** |
| 1 | cms | 20 | 56.31 | **0.46** | 0.07 | 71.9 | **0.6%** |
| 4 | stw | 44 | 53.71 | 53.71 | 2.21 | 96.7 | **55.5%** |
| 4 | cms | 5 | 58.37 | **0.64** | 0.25 | 75.4 | **0.9%** |

- **GC 累计 CPU 时间 cms≈stw**（部分略多：cms 并发标记 + WB remark 重扫，如 map_del 20.8 vs 8.0、alloc_mt P=4 58.4 vs 53.7）——cms 不是"少干活"，而是**把回收搬离 mutator 关键路径**，用少量额外 CPU 换阻塞停顿大幅下降。
- **mutator 阻塞停顿 cms≪stw**：alloc_obj 37.4→4.5ms（**8.3×**）、alloc_mt P=4 53.7→0.64ms（**84×**）、map_ops 4.5→0.57ms（8×）；pause_max 同步更低（alloc_mt 0.07–0.25ms vs stw 2.2–2.9ms）。
- **停顿占墙钟比是核心收益**：stw 在分配密集负载下 GC 阻塞 **38–55%** 墙钟（alloc_mt P=4 过半时间停在 GC），cms 降到 **<1–6%**。这正是 cms 吞吐提速（alloc_obj 1.71×、alloc_mt 1.2–1.7×，§16.4.1 / results-coperf-cms.md §6）的来源。f1/f2 全 0。
- 原始数据 `/tmp/gh155/gctime/*.stats`、汇总 `/tmp/gh155/gctime_table.txt`，脚本 `/tmp/gh155/gc_time.sh`。

### 16.5 结论

1. **GC 主导负载收益显著**：alloc_obj 单 P 1.80×（对 Go 由落后转反超 1.32×）、alloc_mt 1.5–1.9×（P=8 追平 Go）；**停顿降 ~100×**（alloc_mt P=8 累计 70.9ms→0.7ms）——cms 的第一收益是停顿延迟，吞吐是额外红利，与 issue-149「STW 停顿占 alloc_obj 对 Go 差距 ~2/3」的归因吻合。
2. **非 GC 主导负载无回归**：map 系/alloc_list ±5–11% 持平或略胜；纯计算（fib/ack/tak/loop）不涉及 GC，不受影响。
3. **唯一回归场景已修（gh-155，2026-12-24）**：str_concat 型「高 churn + 小存活集」慢 2× 已归因大块路径锁护送（§16.4），经①串/bytes 走 span 尺寸类（GC_SMALL_MAX 2048→21760）+②大块出生 per-P 无锁挂链+③空 span 保留阈值随 max_size 缩放（消除 MADV_DONTNEED 页错误风暴）修复，复测单 P cms/stw **1.03× 反超**、4P 1.01×（§16.4.1），GC 线程累计 23.2→2.43ms、futex 16405→292；7 基准 cms≡stw 逐位一致、三套 gate+压力门槛全绿。**cms 至此无已知回归场景**。
4. **定位**：cms 保持 opt-in（默认 stw），极低 churn 负载 stw 近乎免费、无场景被迫吃亏；全量 cms 试跑零失败（三套 gate + 4408 断言，见 gh-152）。放开全类型验收（决策 B）待拍板。
5. **单 P 也应走 cms（§2.1 决策获数据支持）**：多核单 P alloc_obj 1.80× / alloc_mt P=1 1.87×（跨核重叠）；**真单核仍领先 1.29× / 1.13×**（更少更大周期 + take 式清扫，§16.4 第 5 点）。「单 P → 内联 stw 回退」会丢掉最大实测收益，而唯一输的场景（大块路径错配）与 P 数无关、可另修——不需要按 P 数分叉回收路径。

### 16.6 复现

```bash
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
K=$PWD/build/release/bin/koala
OPTS="--domtree --unroll --recursive-self-inline --strip-lineinfo"
$K -c $OPTS -o /tmp/alloc_obj.klc bench/alloc_obj.kl
go build -o /tmp/alloc_obj_go bench/go/alloc_obj.go
# 三方同调用交错（stw/cms/Go），单 P；alloc_mt 换 KOALA_THREADS/GOMAXPROCS=1/2/4/8
hyperfine -N --warmup 3 --min-runs 10 \
    "env KOALA_THREADS=1 KOALA_GC_MODE=stw KOALA_JIT=1 $K /tmp/alloc_obj.klc" \
    "env KOALA_THREADS=1 KOALA_GC_MODE=cms KOALA_JIT=1 $K /tmp/alloc_obj.klc" \
    "env GOMAXPROCS=1 /tmp/alloc_obj_go"
# GC stats 归因：KOALA_GC_DEBUG=stats 单跑，数周期与 stw1/stw2/total
# strace 锁护送：strace -c -f -e trace=sched_yield,futex ...（§16.4）
# span 路径判别变体（§16.4）：50 轮 × 2000 拼接，串 ≤2KB
cat > /tmp/str_span.kl <<'KL'
func main() {
    var t = 0
    for r in range(0, 50) {
        var s = ""
        for i in range(0, 2000) { s = s + "x" }
        t += s.len()
    }
    print(t)
}
KL
```


