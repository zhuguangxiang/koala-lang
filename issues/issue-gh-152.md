# gh-152. cms 全类型验收放开与 gc.snap_enabled 默认值翻转（决策 B，待拍板）

→ [返回索引](issues.summary.md)

- [ ] 决策 B 拍板与实施：放开 §11.2 全类型 cms 验收 + `gc.snap_enabled` 默认值 0→1（2026-12-23 拍板：独立 issue 跟踪，**暂不解决**）

---

### 详细描述

<details>
<summary>📋 背景与现状</summary>

gh-146（CMS 并发 GC 总跟踪，已归档）收尾时遗留的两个绑定决策：

1. **§11.2 全类型 cms 验收**：cms 目前按「限类型负载」约束运行（class/list/dict/hashset/collections/linkedlist 等已接屏障类型），全类型放开属行为承诺（cms 从「限类型实验」转「全类型可用」），须明确拍板。
2. **决策 B（快照位图默认翻转）**：5.1b 落地时（2026-12-22，设计 v4.11）定为 opt-in——`gc.snap_enabled` 默认 0（`src/runtime/gc_cms.c` gc_init 置 0），白盒测试显式开启；当时 dict 等未接屏障容器的 cms 变更必然误报，故约定「步骤 6 完成后改默认开」。无运行时环境开关；release 编译期剔除位图，不受影响。

**技术前提已具备（2026-12-23）**：步骤 6（6.1 dict / 6.2 hashset / 6.3 collections / 6.4 linkedlist / 6.5 其余静态写点）全部完成，容器缺口全闭合；gc.c 已退役，gc_cms.c 为唯一 GC 实现（设计 v4.21）。三套 gate lit 744/0/1 + C 18/18·18/18·17/17，压力 `all 40` 三 profile 基线 0/480 + 随机 0/240 = 0/2160，cms≡stw 哨兵逐字一致。

</details>

<details>
<summary>⚖️ 暂缓理由（2026-12-23 拍板）</summary>

- 用户拍板：**独立 issue 跟踪，暂时不解决**。两项都不应作为 gh-146 的收尾动作被顺手翻转：放开验收是行为承诺；默认翻转让所有 debug/asan 构建常开快照审计（运行开销已有 callgrind 测量，见 results-5.4.md），需单独评估与裁定。
- 维持现状无功能损失：cms 仍由 `KOALA_GC_MODE=cms` opt-in，限类型负载约束（gc.h / 设计 §12）继续有效；白盒测试显式开启 `snap_enabled`，校验覆盖不缩水。

</details>

<details>
<summary>🧪 全量 cms 试验性验收（2026-12-23，导出 KOALA_GC_MODE=cms）</summary>

用户指令：以环境变量方式让全量回归与全量库在 cms 下运行（不改任何默认值）。先 `cmake --build build/debug --target install` 安装当前树（22:03，此前安装版为 6.2 改造前），再依次执行：

| 项目 | 结果 |
|---|---|
| ./test-debug.sh（cms env） | lit **744/0/1** + C **18/18**，全量重建 189 步 |
| ./test-release.sh（cms env） | lit **744/0/1** + C **18/18** |
| ./test-asan.sh（cms env） | lit **744/0/1** + C **17/17**，**0 份 ASan/LSan 报告** |
| ./build-std-koala-examples.sh（cms env） | std 9 包构建（std 无独立测试目录，其测试即 lit 套件）；koala **29 包** ×{JIT, no-JIT} + demo **3 包** ×{JIT, no-JIT}，250 组 Result 合计 **4408 断言 0 失败** |

口径说明：lit 转发 KOALA_* env（lit.cfg），故**全部 744 个 lit 用例**（含非 GC 专项的普通用例）都在 cms 下运行——即一次事实上的「全类型」试跑；4 个 stw 语义 C 测试（c_gc/c_gc_shadowstack/c_proc/c_proc_asan）由 ctest ENVIRONMENT 钉 stw，不受导出影响（设计如此）。生效抽查：安装版 koala 跑 hashset 回归 @512K，cms 13 周期、stw1/stw2 非零、sentinel「hashset satb ok」+ sum=13555980 与留档一致；默认（不设 env）对照 stw1/stw2=0，确认默认仍 stw。

**结论**：全类型 cms 试跑零失败，为拍板放开 §11.2 验收提供了直接实证；默认值翻转（snap_enabled）仍未实施，本单保持待拍板。

</details>

<details>
<summary>🚀 co_perf cms 收益实测（2026-12-23，留档 results-coperf-cms.md）</summary>

用户指令：跑 docs/koala_co_perf.md 与 Go 对比的基准看 cms 收益。release JIT 全优化预编译，hyperfine 同会话 stw/cms/Go 三方交错 A/B，7 基准输出三方逐位一致：

- **GC 主导负载收益显著**：alloc_obj 单 P 纯计算 89.2→49.5 ms（**1.80×**，对 Go 由落后转**反超 1.32×**）；alloc_mt 垃圾密集并发 **1.5–1.9×**（P=8 对 Go 从 stw 落后 1.75× 收至**基本追平 1.08×**）。stats 归因：alloc_mt P=8 stw 27 周期全停世界累计 70.9 ms vs cms 4 周期总停顿 0.7 ms。
- **非 GC 主导负载无回归**：map 系/alloc_list ±5–11% 持平或略胜。
- **已知代价场景**：str_concat（单任务高 churn、存活集极小）cms 慢 2×（单 P）/1.4×（P=4）。深挖归因（代码+strace/taskset 实证）：串 >2KB 走大块路径（每串 calloc+全局 gc.lock 挂链），`gc_co_sweep_large` 每批持锁扫 ≤64 节点后 sched_yield，与继续分配的 mutator 形成 **gc.lock 护送**（cms 16847 futex+2203 yield vs stw 6 futex）；浮动垃圾使 large_list 膨胀（used 200KB→10.7MB）放大批数与争用；单核抢核为叠加因素（taskset 单核 7×）。stw 清扫停世界零争用、全程 GC 仅 1.2ms，是此类负载的最优情形。候选优化：串/bytes 走 span 尺寸类、大块出生无锁挂接、自适应 yield。**判别实验已证明回归非 cms 本征**：同型 churn 改走 span 路径（50 轮×2000 拼接、串 ≤2KB、100MB churn）cms 24.5ms **反超 stw 30.6ms（1.25×）**、used 恒 ~400KB——修串分配路径即消除回归并转为收益。拍板放开验收时应记入已知取舍或另立优化 issue。**时延补测（同日）**：cms 最大停顿普遍低一个数量级（alloc_obj 22.7×、alloc_mt P=8 21.9×、累计停顿 125×），唯 map 系 pause_max 反劣 stw 2.7×（6.0 vs 2.3ms）——根因为 dict 扩容无轮询 memcpy 拉长 STW-1 握手（gdb 实证），已立 gh-153；数据见 results-coperf-cms.md §3.1 / co_perf §16.3。

</details>

<details>
<summary>🔗 关联</summary>

- GitHub: zhuguangxiang/koala-lang#152。
- 来源：gh-146 步骤 5.1b 决策 B + §12 分期边界现状（2026-12-23 拆出独立留档，gh-146 随之归档关单）。
- 设计文档：`docs/koala_gc_cms.md` §11.2 / §11.3（决策 B）/ §12 分期边界现状。
- 开销测量：`test/test-bench/gc/results-5.4.md`（callgrind 快照位图占比）。

</details>

---

### 修复方案

<details>
<summary>🛠 实施要点（拍板放开后）</summary>

- `gc.snap_enabled` 默认值 0→1（仅 debug/asan 编译期路径；release 编译剔除不受影响）；白盒显式开启代码可保留（幂等）。
- 放开 §11.2 全类型 cms 验收：解除 gc.h 注释与设计 §12 的 cms 限类型负载约束，「分期边界现状」节同步改写。
- 视需要在压力脚本 `WORKLOADS` 补全类型混合负载（现有 6 负载已覆盖全部已接屏障容器）。

</details>

<details>
<summary>🧪 验证要求</summary>

- 三套 gate（./test-debug.sh / ./test-release.sh / ./test-asan.sh）全绿；快照默认开后 debug/asan 白盒与压力按默认值运行（不再显式开启）。
- 压力门槛 `test/stress/gc_cms_stress.sh` `all 40` 三 profile 0 失败 + cms≡stw 哨兵逐字一致。
- 复测快照默认开的运行开销（debug/asan），留档 results 供后续裁定参考。

</details>
