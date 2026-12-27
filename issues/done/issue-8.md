# 8. 未捕获的运行时错误退出码为 0

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-27）：未捕获运行时错误按失败类别退出 —— 顶层 `__init__` 254、`main()` 253（退出码模型见 [#60](issue-60.md)，用户裁定 init=254 / main=253 / --test 失败=252 / 编译错误=255）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`print(l[-4])` 报 `Error: list index out of range` 并打印 traceback，但 `koala` 进程**退出码是 0**。

</details>

<details>
<summary><b>💥 影响</b></summary>

lit 里无法用 `not koala ...` 断言失败 —— 测试框架依赖退出码判定，退出码 0 会让「本该失败」的用例被记为通过。

</details>

<details>
<summary><b>🧬 根因</b></summary>

两个吞码点（传播链本身完好：`run_main` → `first.status` → `kl_run_first_g` → `koala_run_file` → `run_klc` → `main` 逐层透传）：

- `kl_run_init`（`src/runtime/load_module.c`）：模块顶层代码（`__init__`）的未捕获异常只打印 traceback 就吞掉。原复现是顶层语句，panic 正发生在这里——只改 `run_main` 修不全；
- `run_main`（`src/runtime/vm.c`）：`func main()` 内未捕获异常打印后恒 `return 0`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施</b></summary>

- `include/koala.h`：新增 `KL_EXIT_INIT_ERROR 254` / `KL_EXIT_MAIN_ERROR 253` / `KL_EXIT_TEST_FAILED 252`；
- `src/runtime/load_module.c`：`kl_run_init` 异常路径置 `_init_failed`，新增 `kl_has_init_error()`（声明在 `modobj.h`，仿 `kl_has_load_error` 模式）；
- `src/runtime/vm.c` `run_main`：init 标志 → 254（无 `main` 时也检查），`main` 未捕获异常 → 253，init 优先于 main；
- `src/runtime/run_test.c`：init 标志 → 254；用例失败 → 固定 252（原返回失败数，256 会回绕成 0）；
- 255 无需改：koalac 所有错误路径已 `return -1`（即 255），驱动透传；
- 27 个期望 panic 的存量用例 RUN 行加 `not`（26 个 test-run + `parse_args.test` 2 处）；新增 4 个退出码回归用例 `test_exit_code_{init,main,test,compile}.kl`（`not` + `sh -c '...; test $? -eq N'` 双断言，init/main 含 JIT 变体）。

</details>

<details>
<summary><b>🧪 验证</b></summary>

- 新二进制实测退出码：顶层 panic 254、main panic 253、`--test` 失败 252、`--test` 全过 0、`--test` 下 init panic 254、正常 0、`sys.exit(3)` 3、编译错误 255、模块加载失败 255、JIT（threshold=1）main 253 / init 254、spawn G 未捕获错误 0（边界）；
- 三套全量回归（2026-12-27）：debug lit 782 过 / 3 unsupported / 0 失败、ctest 18/18；release lit 782 / 3 / 0、ctest 18/18；asan lit 782 / 3 / 0、ctest 17/17；三脚本退出码均 0。

</details>

<details>
<summary><b>🚧 边界</b></summary>

- spawn 的 G 自身未捕获错误不影响进程退出码（`co_g.c` 只打印，对齐 Python 线程语义）；但 G 内 import 的初始化 panic 会置全局标志从而影响退出码（罕见边界）；
- 顶层 panic 后 `main()` 是否仍执行维持既有行为（本次只改退出码，不改控制流）；
- `func main() int` 不作退出码通道（[#60](issue-60.md) 项 2 已裁定：main 没有返回值，主动退出码只有 `sys.exit`）。

</details>