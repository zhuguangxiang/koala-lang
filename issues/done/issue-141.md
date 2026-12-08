# 141. 降低每 G 的 C 栈开销：main G 独享 8M，task 默认 512K（KOALA_MAIN_CSTACK）

← 返回 [问题列表](../issues.summary.md)

- [x] 定位页表开销根因：`MADV_GUARD_INSTALL` 的 PTE 标记使 guard 与栈顶各占一个页表页（8KB/G），与 RSS 无关、与 C 栈大小直接相关
- [x] 新增 `KOALA_MAIN_CSTACK`（默认 8M，仅 main G，region 不进池）；`KOALA_CO_CSTACK` 只作用于 task，两个环境变量并存
- [x] 实测解释器每层 C 栈：release ≈ 230B（512K ≈ 1800 层），debug 帧大 ~5×（512K ≈ 300 层）；JIT 512K ≈ 6000–8000 层
- [x] task 默认 C 栈 8M → 512K；100 万 G 实测 RSS 4.52GB 不变、VmPTE 8.04 → 5.01GB，总量 12.56 → 9.53GB（-24%）
- [x] 5 个依赖 main 栈的 lit 用例改用 `KOALA_MAIN_CSTACK`；新增 `test_task_cstack_default.kl` 与 `test_fiber.c` 的 main region 用例
- [x] 全量回归 lit 691/691 + C 13/13 通过；默认配置（无任何环境变量）100 万 G 正常退出
- [x] 文档更新：并发设计 §5.4 尺寸表（中英）、`koala_co_perf.md` 顶部更新说明

---

### 详细描述

<details>
<summary>📋 现象</summary>

issue #140 落地 `MADV_GUARD_INSTALL` 后，100 万空闲 G 可正常创建（66 VMA），但总内存 ≈ 12.5GB（RSS 4.5GB + VmPTE 8GB）。其中页表开销比旧 mprotect 方案**翻倍**（8KB/G vs 4KB/G），成为新的优化目标。8M 的 `KOALA_CO_CSTACK` 默认值本身不占物理内存（懒提交），但决定了页表页的数量。

</details>

<details>
<summary>🧠 根因</summary>

一个页表页覆盖 2MB 对齐的地址窗口。region 布局为 `[guard 页 @ lo][C 栈 8M][VM 栈 2M]`，guard 在 `lo`、栈顶在 `mid`，相距 8M 必然落在不同 2MB 窗口：`MADV_GUARD_INSTALL` 在 `lo` 侧预装 PTE 标记占一个页表页，栈顶触页再占一个 → 8KB/G。C 栈调小后 `lo` 与 `mid` 大概率同窗口，共用一个页表页：512K 时理论 ~5GB/百万 G，256K ~4.5GB（实测吻合）。RSS 只取决于触页数，与栈大小无关。

</details>

<details>
<summary>📊 验证（实测数据，kernel 7.0，debug 构建，KOALA_THREADS=1）</summary>

100 万空闲 G（`bench/co_idle.kl` 改 N，峰值采样 /proc/status）：

| task C 栈 | 峰值 RSS | 峰值 VmPTE | 合计 | VMA | exit |
|---|---|---|---|---|---|
| 8M（旧默认） | 4.52GB | 8.04GB | 12.56GB | 56 | 0 |
| **512K（新默认）** | 4.52GB | 5.01GB | **9.53GB** | 73 | 0 |
| 256K | 4.52GB | 4.51GB | 9.03GB | 69 | 0 |

**⚠️ 口径注记（issue #142 补，2026-12-08 复测）**：上表测于 `KOALA_THREADS=1`——该配置没有 worker M（`kl_threads_start(n)` 只起 n−1 个），`time.sleep` 阻塞唯一的 M，G 在 cancel 前从未运行；「峰值 RSS 4.52GB」实为「已 spawn 未运行」G 的足迹（1 页 FiberFrame + ~0.5KB 堆/G）。真 parked G（`KOALA_THREADS≥2`）当时 RSS 为 8.57GB，#142 共享页后为 4.57GB。**VmPTE 结论不受影响**：页表只取决于地址布局（guard 与栈顶的距离），与 G 是否运行无关。复测 `KOALA_THREADS=2` + `KOALA_CO_CSTACK=8M`（#142 后的二进制，100 万真 parked G）：RSS 4.57GB + VmPTE **8.04GB**，与上表完全一致；512K 为 5.01GB。main/task 分离方案对真 parked G 同样成立，保留。

task 内递归深度（`depth(n)`，溢出时 `get()` 返回 nil）：

| task C 栈 | release 解释器 | debug 解释器 | JIT（512K） |
|---|---|---|---|
| 256K | 500–1000 层 | <500 层 | 3000–4000 层 |
| 512K | 1500–2000 层 | 300–400 层 | 6000–8000 层 |
| 1M | 4000–6000 层 | 500–1000 层 | — |

选 512K：release 解释器 ~1800 层，超过 Python 默认递归上限 1000；256K 仅 ~800 层不够。debug 帧大 ~5× 属构建差异，深递归测试均显式设置栈大小，不受默认值影响。

</details>

<details>
<summary>⚠️ 测量注意事项（环境陷阱）</summary>

- PATH 上的 `koala`（`~/.local/bin/koala`）是旧安装副本，`build-debug.sh` 的 install 行被注释不会刷新它；且 `env.sh` 把 `~/.local/lib` 加进 `LD_LIBRARY_PATH`，新二进制会误载旧 `libkoala.so`（症状：`undefined symbol: kl_spawn_main`，或旧 mprotect guard 撞 VMA 上限）。测量必须用 `build/debug/bin/koala` 并把 `build/debug/lib` 前置到 `LD_LIBRARY_PATH`（同 `test-debug.sh`）。
- 首轮深度测量误用旧 release 安装库，数字与 debug 差异巨大；对比构建类型后重测，上表已区分 release/debug。

</details>

---

### 修复方案

<details>
<summary>🛠️ 实施（已落地）</summary>

- `src/runtime/fiber.c` / `include/runtime/fiber.h`：`CoConfig` 新增 `main_c_size`（`KOALA_MAIN_CSTACK`，默认 8M，页对齐）；`kl_region_new` 拆出按尺寸分配的 `region_new(c_size)`；新增 `kl_region_new_main()`（置 `Region.no_pool=1`）；`kl_region_recycle` 遇 `no_pool` 直接 munmap，池内尺寸统一；`KOALA_CO_CSTACK` 默认 8M → 512K。
- `src/runtime/proc.c` / `include/runtime/proc.h`：`kl_spawn` 拆出 `spawn_with_region`；新增 `kl_spawn_main()` 用 main region。`src/runtime/vm.c` 的 `kl_run_first_g` 改调 `kl_spawn_main`。
- 语义：`KOALA_MAIN_CSTACK` 只影响 main G，`KOALA_CO_CSTACK` 只影响 task，两者并存；脚本主流程递归深度不变（main 仍 8M），用户脚本无需修改。
- 测试：`test_interpreter_stack.kl`、`test_jit_stack_overflow.kl`、`test_interpreter_stack_tail.kl`、`test_jit_direct_call.kl`、`test_jit_direct_call_frames.kl` 中调 main 栈的 `KOALA_CO_CSTACK` 改为 `KOALA_MAIN_CSTACK`；新增 `test_task_cstack_default.kl`（默认 512K 下 200 层成功、无界递归在 task 内报 stack overflow、64K 时 200 层也溢出）；`test_fiber.c` 新增 main region 尺寸/布局/不进池用例。

</details>

<details>
<summary>🧭 曾讨论的备选</summary>

- 全局统一调小（含 main）：改动最小，但脚本主流程解释器递归深度变浅，且 5 个现有测试语义失效，否决。
- guard 与栈顶强制同 2MB 窗口（对齐裁剪）：页表稳定 4KB/G，但需多映射再裁剪，复杂度高，留作后续优化。
- 可增长/分段栈：C 帧含裸指针不可拷贝（同 Go 的限制），否决。
- 减小解释器每层 C 帧（debug ~1.3KB/层）：收益未知，留作后续讨论。

</details>
