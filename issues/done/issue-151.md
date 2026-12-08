# 151. 协程栈余量未按 region 约束：小 MAIN_CSTACK 首帧即 overflow

← 返回 [问题列表](../issues.summary.md)

- [x] `c_margin` 按 region 计算：`min(KOALA_CO_CMARGIN, 可用 C 栈 / 2)`，main / task 各自生效，且已扣除共享页 `page/4`
- [x] `co_cfg_ready` / `co_guard_madv` 改原子读写；`mprotect` 失败时 debug 警告
- [x] 核实 main region `munmap` 发生在已切离该栈之后（`done_on_sched` / `kl_procs_abandon`），安全
- [x] 测试加固：`test_fiber.c` 固定 env + margin 断言；tail 用例改页大小无关深度；新增 `test_small_cstack_margin.kl`

---

### 详细描述

<details>
<summary><b>🔍 问题现象与根因</b></summary>

commit `100799931d7`（协程 C 栈 / VM 栈共享页 + guard 页 + main 独立栈）review 发现：

- `kl_co_config` 的溢出余量保护 `if (c_margin >= c_size) c_margin = c_size / 2`
  只按 **task 栈**（`KOALA_CO_CSTACK`，默认 512K）计算，未按 **main 栈**
  （`KOALA_MAIN_CSTACK`）计算，也未扣除共享边界页占用的 `page/4`。
- `proc.c` 的 `co_bind_region` 对所有 region 统一用全局 `kl_co_c_margin()`：
  `c_stack_limit = lo + guard + margin`。当用户把 main 栈配到 ≤ 64K 时，
  64K 默认 margin 吞掉全部（或几乎全部）C 栈，**第一帧即报 stack overflow**。
- 实测（debug 解释器，`bench/fib.kl`）：`KOALA_MAIN_CSTACK=64K` / `96K`
  均 `stack overflow`，`128K` 正常。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```bash
KOALA_MAIN_CSTACK=64K KOALA_JIT=0 koala bench/fib.kl
# 修复前：Error: stack overflow（首帧即溢出）
# 修复后：102334155
```

</details>

<details>
<summary><b>📋 同批 review 的其他发现</b></summary>

- `co_guard_madv`、`co_cfg_ready` 全局变量多线程读写无原子保护（TSan 会报）；
  实际首次调用发生在 worker 启动前，且竞争写入值相同，属良性但应显式化。
- `region_guard` 的 `mprotect(PROT_NONE)` 返回值未检查，guard 安装失败静默，
  此后 C 栈溢出会越界写坏内存而非 fault。
- `no_pool` 的 main region 回收走 `munmap`（旧实现只 `madvise DONTNEED`），
  需确认发生在已切离该栈之后。**核实结论：安全**——`release_exec` 仅在
  `done_on_sched`（调度器栈，G 已 mcall 切走）与 `kl_procs_abandon`
  （finalize，G 已停）调用，注释亦明确 "not on its own stack"。
- 测试脆弱：`test_interpreter_stack_tail.kl` 写死 `descend(14569)` 依赖 4K 页
  （共享页给 VM 栈加 `page/4`，16K/64K 页 arm64 边界不同）；`test_fiber.c`
  未固定 `KOALA_CO_CSTACK` / `KOALA_CO_VMSTACK`，环境导出会导致断言误报。
- task 默认栈 8M→512K 的用户可感知回退（报错提示 / 文档 / CLI）归入
  [issue-150](../issue-150.md) 的 CLI 工作，不在本条重复跟踪。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施修复</b></summary>

- `include/runtime/fiber.h`：`Region` 新增 `c_margin` 字段（每 region 的有效余量）。
- `src/runtime/fiber.c`：
  - `region_new` 计算 `r->c_margin = min(co_cfg.c_margin, r->c_size / 2)`，
    `r->c_size` 已扣除共享页 `page/4`；删除 `kl_co_config` 里按 task 栈的
    全局 clamp（语义移到 per-region）。
  - `co_cfg_ready` 改 acquire/release 原子，注释说明首次调用在 worker 启动前；
    `co_guard_madv` 改 relaxed 原子。
  - `mprotect` 失败时 `log_warn`（debug 可见，release 为 no-op）。
- `src/runtime/proc.c`：`co_bind_region` 改用 `r->c_margin`。
- 测试：
  - `test/test-c/test_fiber.c`：`main` 固定 `KOALA_CO_CSTACK=512K`、
    `KOALA_CO_VMSTACK=2M`；`test_main_region` 新增 margin 断言。
  - `test/test-run/test_interpreter_stack_tail.kl`：深度改 14000（任何页大小
    都 fit）/ 15000（任何页大小都溢出），不再依赖 4K 页的精确单帧边界。
  - 新增 `test/test-run/test_small_cstack_margin.kl`：main 128K / task 64K ×
    解释器 / JIT 共 4 条 RUN，浅递归 + `co.spawn` 验证小栈可用
    （main 用 128K 而非 64K：debug 下 std 模块 `__init__` 需要 >31.5K C 栈）。

</details>

<details>
<summary><b>✅ 验证</b></summary>

- `test_fiber` 16/16 通过（含新 margin 断言）。
- lit：`test_interpreter_stack.kl` / `test_interpreter_stack_tail.kl` /
  `test_small_cstack_margin.kl` 全过（debug）。
- 原始复现：debug 解释器 `KOALA_MAIN_CSTACK=64K/96K/128K` 跑 `bench/fib.kl`
  均输出 `102334155`。
- 全量回归：debug **693/693** lit + **13/13** ctest；release **693/693** + **13/13**。
- ASan（`detect_leaks=1`，正确加载 ASan 库后）：lit **692/693**、ctest **11/12**，
  仅剩 issue-147 的两个既有失败（`test_task_cstack_default.kl` / `c_fiber`，
  ASan 红区放大栈帧），无新增失败；新增小栈用例与 dict 用例全过。
- 排查插曲：ASan lit 一度报 `test_ut_dict_compact.kl` 断言 `tp` 失败，
  根因是 `build/asan` 的 `lit.site.cfg.py` 烘焙的 `LD_LIBRARY_PATH` 缺
  `build/asan/lib`，ASan 可执行文件混载了 `~/.local/lib` 的非 ASan 安装库；
  按 `test-asan.sh` 方式重新 configure 后消失。已另记 issue-152。

</details>
