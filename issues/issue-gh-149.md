# gh-149. 显式 gc.collect 挂起 G、不占住 M（cms M6 优化 B，已拍板暂缓）

→ [返回索引](issues.summary.md)

- [x] 可行性三前提核实 + 补充核实（M 不交 P / 工作窃取缓解，2026-12-22 只读完成）
- [ ] 实现 B（显式 `gc.collect` 挂起 G、不占住 M）：已拍板暂缓，待重启条件满足再启动

---

### 详细描述

<details>
<summary>📋 背景与现状</summary>

gh-146 §9.2 优化 A（2026-12-22）已把 cms minor 触发改为 `gc_cms_kick` 异步唤醒即返回，热路径 mutator 不再阻塞到周期结束——主要矛盾已解决。显式 `gc.collect` 与 over-max OOM 门保持同步 ticket，当前以 cond_wait 阻塞整个 M（`gc_collect`，gc_cms.c:2084–2098）：语义正确、无死锁——等待前已 `kl_enter_safepoint` 计入停稳，GC 线程独立推进。

B 即 M6 的「挂起当前 G、不占住 M」优化：等待期间 park 当前 G，M 回调度器跑其它就绪 G，周期结束后由 GC 线程 unpark。

</details>

<details>
<summary>🔍 可行性核实（三前提均成立）</summary>

1. **`unpark` 无 P 安全**：GC 线程（无 ThreadState）调用时走 `global_runq_put`（co_g.c:155–160），不会崩。
2. **`kl_g_park` 仅对 RUNNING G 生效**，其它情况直接解锁返回（co_g.c:222–226）——非 G / 无 G 调用方**必须回退 cond_wait**，否则不等待就返回，破坏同步语义。
3. **队列锁嵌套可规避**：独立 `collect_mu` + 原子 done 镜像，等待方不持 `gc.lock` 读 done，GC 线程释放 `gc.lock` 后再 unpark，无锁序倒置、无丢唤醒。

</details>

<details>
<summary>🔎 补充核实（2026-12-22，只读）</summary>

- **M 不交出 P**：M:P 静态 1:1 绑定（co_m.c `allm[i] holds allp[i]`），全库无 handoffp / P 交接机制，cond_wait 期间 M 保持持有 P。「先交出 P」的折中在当前架构下并不比 B 便宜，**不成立**，排除该中间方案。
- **工作窃取缓解占 M 影响**：调度器有窃取（co_p.c `runq_steal`，runnext 不可偷），阻塞期间该 P 本地 runq 的 G 仍可被空闲 M 偷走执行。B 的实际收益进一步缩小（仅 runnext 的 G 与该 M 本身受困）。
- **无死锁前提**：`gc_collect` 等待前已 `kl_enter_safepoint`（gc_cms.c:2089），GC 线程不把该 M 算作待停 mutator，独立推进。

</details>

<details>
<summary>⚖️ 暂缓理由（2026-12-22 拍板）</summary>

- A 已解决主要矛盾（热路径 minor 触发不再阻塞 mutator）；B 仅惠及「显式 `gc.collect` 高频调用且当时有其它就绪 G」的场景，收益有限且无 benchmark 佐证。
- 涉及调度器唤醒时序，改动与测试成本中等；当前基线全绿（三套回归 + 压力门槛三 profile ×40 = 0/160），不宜再动调度路径。
- 维持现状，推进 gh-146 步骤 5.1（VERIFY 分级 + 快照位图）。

</details>

---

### 修复方案

<details>
<summary>🛠 实现要点（若重启）</summary>

- 仅显式 `gc.collect` 的 native 绑定（`gcmod_collect`，src/modules/gc.c:120）走挂起路径；分配门 over-max 路径与无 G 线程仍 cond_wait。
- 新增 `WAIT_GC` reason、`collect_mu` + `collect_waiters` 队列、原子 done 镜像。
- 等待方：持 `collect_mu` 检查 done 镜像后 `kl_g_park(WAIT_GC, ...)`；非 RUNNING G / 无 G 回退 cond_wait（前提 2）。
- GC 线程：`gc.done = target` 后释放 `gc.lock`，再持 `collect_mu` 逐个 unpark（前提 3）。

</details>

<details>
<summary>🧪 测试要求与现有覆盖</summary>

- 重启时需新增：白盒 + 一个「多 G 频繁 gc.collect」的 lit，断言等待期间其它 G 有进展。
- **现有覆盖已核实（2026-12-22）**：`test_gc_cms_pressure.kl:42`（main G 每 10 步 `gc.collect()`，共 10 次）与 `test_gc_cms_task_meta.kl:40`（每 5 步，共 10 次）均在 200 worker G 场景下调用显式 collect，并经 `test/stress/gc_cms_stress.sh`（asan ≥40 下限）反复压过——**同步语义与无死锁已有压力证据**。
- 缺的是**挂起路径断言**（M 不占住、其它 G 进展）：压力脚本只看退出码，测不出吞吐/进度。重启 B 时新增专用 workload 挂进脚本 `WORKLOADS` 列表即可，**脚本本身无需改**；VERIFY 已在 debug/asan 编译期强制（5.1a 落地，无运行时开关），压力运行自动生效。

</details>

<details>
<summary>🔁 重启条件</summary>

- 出现多 G 下频繁 `gc.collect` 的实际业务场景；或
- benchmark 显示等待期间 M 被占住导致吞吐明显下降（注意先排除工作窃取已缓解的部分）。

</details>

<details>
<summary>🔗 关联</summary>

- GitHub: zhuguangxiang/koala-lang#149。
- 来源：gh-146 步骤 4.5 M6 复核 → §9.2 优化 A 实施时的 B 分析（2026-12-22），拍板暂缓后独立留档。
- 设计文档：`docs/koala_gc_cms.md` §9.2 M6（已链接本 issue）。

</details>