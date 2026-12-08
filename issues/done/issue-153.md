# 153. fast-exit 在 map_fill/map_del 上反而更慢：与「跳过释放必更快」预期矛盾

← 返回 [问题列表](../issues.summary.md)

- [x] 已结案（测量偏置，非代码回退）：随机轮序 12 轮 A/B + minor fault + callgrind 证实 fast 路径不慢于 full；固定交替会话的「map_fill/map_del on 更慢」为轮序相关偏置；新增 `test_fast_exit.kl` 守护

---

### 详细描述

<details>
<summary><b>📌 现象</b></summary>

- 2026-12-09 刷新 `docs/koala_co_perf.md` 时补测 fast-exit（release JIT，预编译
  `.klc` 全优化，同会话 off/on 交错 5 轮，原始墙钟 ms 中位）：

  | 基准 | off | on（--fast-exit） | on/off |
  |---|---|---|---|
  | alloc_obj 1M | 184 | 164 | **0.89（快 1.12×）** |
  | map_ops 1M | 285 | 250 | **0.88（快 1.14×）** |
  | map_fill 1M | 112 | 143 | **1.28（慢）** |
  | map_del 1M | 191 | 211 | **1.10（慢）** |

- map_fill 逐轮 off/on：119/169、121/176、112/143、103/127、105/142——**5/5 轮
  on 更慢**；map_del 4/5 轮 on 更慢。
- **跨会话矛盾**：更早的 fast-only 会话 map_fill on 中位 ≈ 111 ms（107–123），
  与交错会话的 off（112）相当、远快于同会话 on（143）。
- map_ops 与 map_fill 退出时堆足迹相同（同一个 1M entry 大 dict，map_ops 只多
  1M 次 lookup），fast-exit 跳过的释放工作量应相同，但一快一慢，绝对差
  −35 ms vs +31 ms，方向相反。
- issue-145 当时（链式 hashmap 基线）map_ops fast 增益 1.027–1.071×、alloc_obj
  1.144×；本次 alloc_obj 1.12× 与其一致，map_fill/map_del 的负增益为新现象。

</details>

<details>
<summary><b>🔬 最小复现</b></summary>

```bash
source env.sh
export LD_LIBRARY_PATH=$PWD/build/release/lib:$LD_LIBRARY_PATH
K=$PWD/build/release/bin/koala
$K -c --domtree --unroll --recursive-self-inline -o /tmp/map_fill.klc bench/map_fill.kl
# 同会话交错各 5 次，取中位：
$K /tmp/map_fill.klc                 # off ≈ 112 ms（交错会话）
$K --fast-exit /tmp/map_fill.klc     # on  ≈ 143 ms（交错会话，5/5 更慢）
# 但单独连跑 on 5 次又回到 ≈ 111 ms——会话/轮序相关，机制未明
```

</details>

<details>
<summary><b>🧩 根因初步分析（未证实）</b></summary>

- fast-exit 只改退出路径（`gc_stop` 替代 `gc_fini`，跳过 `_free` 钩子），运行期
  代码路径完全相同；「跳过工作反而更慢」在机制上不应成立，怀疑测量环境因素：
  - **THP/页对齐运气**：map_fill 主导成本是稠密数组增长的大块 memcpy + 缺页，
    24 MB 级分配是否拿到透明大页随进程地址布局波动，可致 ±30%；
  - **轮序相关效应**：off/on 固定交替，若存在与轮序相关的系统状态（内存碎片、
    CPU 频率、后台负载），会系统性地偏置其中一侧；
  - 退出时内核 `exit_mmap` 与用户态 `free→munmap` 的成本差异（理论上同量级）。
- 也不排除 fast-exit 路径存在未预期的额外工作（需 strace/perf 对比两路径的
  退出段 syscall 与耗时）。
- 本机 perf 不可用（issue-145 记录），可用 callgrind 对比退出段 Ir、
  `/usr/bin/time -v` 对比 minor fault 与退出耗时。

</details>

---

<details>
<summary><b>📊 调查结论（2026-12-09）</b></summary>

- **随机轮序 12 轮 A/B**（`/tmp/issue153_ab.sh`，每对 off/on 顺序随机，
  `/usr/bin/time -f '%e %R'` 记墙钟 + minor fault，日志 `/tmp/issue153_ab.log`）：

  | 基准 | off 中位 | on 中位 | 效果 | minor fault off/on |
  |---|---|---|---|---|
  | alloc_obj | 180 ms | 150 ms | **快 1.20×** | 37671 / 37670 |
  | map_ops | 240 ms | 225 ms | **快 1.07×** | 14242 / 14242 |
  | map_fill | 110 ms | 115 ms | ≈1.0×（10 ms 分辨率内平手） | 14242 / 14242 |
  | map_del | 170 ms | 170 ms | ≈1.0× | 15747 / 15746 |

- **minor fault 两侧逐轮一致（±1–2）**：运行期行为完全相同，差异只在退出段。
- **callgrind map_fill**：off 总 Ir 558,030,449 vs on 556,726,483（**−1.30M，
  −0.23%**）；on 侧无 `gc_fini`/`dict_free`/`dictmap_fini` 条目（按设计跳过），
  `gc_stop` 两侧相同——fast 路径**无任何额外工作**。
- **结论**：固定 off/on 交替会话中 map_fill 5/5、map_del 4/5「on 更慢」
  （+31/+20 ms）在随机轮序下消失，判定为**轮序相关的测量偏置**（固定交替使
  每个 on 进程总紧跟同基准 off 进程的显式 munmap 之后，系统页/THP 状态相关；
  具体机制不再深究），**非代码回退**。
- 增益规律与机制自洽：fast-exit 收益 ∝ 退出时需逐对象释放的 **GC 对象数**
  （alloc_obj 1M 对象 → 30 ms），而非 dict 大数组体积（map_fill/map_del 的
  dictmap_fini 只是几次大块 free，本就便宜 → ≈0）。
- **守护测试**：新增 `test/test-run/test_fast_exit.kl`（默认 / `--fast-exit` /
  `KOALA_FAST_EXIT=1` / `KOALA_JIT=0 --fast-exit` 四配置同一 CHECK 流），
  debug/release/asan 单测均过；co-perf 报告 §13.6 已补复测注记。

</details>

---

### 修复方案

<details>
<summary><b>🛠 调查步骤（已完成）</b></summary>

- [x] 随机化轮序（off/on 随机交替）扩大到 12 轮 + `/usr/bin/time -v` minor
  fault 计数：偏置消失，fault 两侧一致，排除真实回退。
- [x] callgrind 对比 off/on 总 Ir 与退出段函数：−0.23%，fast 无额外工作。
- [x] 在 co-perf 报告 §13.6 补注「固定交替会话的负增益为测量偏置；增益随
  GC 对象数而非 dict 体积」（issue-145 已归档，结论以本详情页为准）。
- [x] 新增守护测试 `test_fast_exit.kl`（四配置输出一致），三构建通过。
- 原「若确认为 fast 路径真实回退」分支：**不适用**（未复现真实回退）。

</details>
