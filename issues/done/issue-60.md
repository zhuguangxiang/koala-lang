# 退出码模型

← 返回 [问题列表](../issues.summary.md)

- [x] 项 1：panic 退出码非 0 已实施（2026-12-27，用户裁定模型：**init=254 / main=253 / --test 失败=252 / 编译错误=255**，`sys.exit(code)` 原样透传；同 [#8](issue-8.md)）
- [x] 项 2：已裁定（2026-12-27，用户）：**main 没有返回值，不支持 `func main() int`**；主动指定退出码只有 `sys.exit(code)` 一条通道

> 来源：`docs/Koala_TODO.md` §19（待定）

---

### 详细描述

<details>
<summary><b>🔍 现状</b></summary>

`sys.exit(code = 0)` 已实现（`libs/std/sys/__sys__.kl` + `src/modules/sys.c`），但退出码通道**不完整**：

- `kl_run_main`（`src/runtime/vm.c`）在异常路径只打印异常，`koala_run_file` 恒返回 0 —— panic 的 Koala 程序在 shell 看来是**成功退出**。
- `main` 的返回值被丢弃（`kl_run_main` 拿到 `TValue` 只判 `is_error`），`main` 签名不受约束。

</details>

<details>
<summary><b>📅 Update (2026-11-06)</b></summary>

`koala x.kl` 在 panic 之后仍然 exit 0；而 `koala x.kl ++ --test` 在某个 `@test` 失败时 exit 1。

`test-run/test_shift_traceback.kl` 在顶层 panic，因此它的 RUN 行没有 `!` —— 第 1 项做完后需要补上。

</details>

<details>
<summary><b>📅 Update (2026-12-27)</b></summary>

项 1 落地（同 [#8](issue-8.md)）。用户裁定退出码模型：**init=254 / main=253 / --test 失败=252 / 编译（koalac）错误=255**，`sys.exit(code)` 原样透传。排查发现吞码点有**两处**：`kl_run_init`（顶层 `__init__`，原 #8 复现正发生在这里）与 `run_main`（`func main()`）；传播链其余环节完好。另 `--test` 原返回失败数，256 会回绕成 0，一并收敛为固定 252。

项 2 同日裁定（用户：「main 没有返回值」）：不支持 `func main() int` 作退出码通道，取保底方案——`main()` 无返回，主动指定退出码只有 `sys.exit(code)` 一条通道。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施（项 1）</b></summary>

- `include/koala.h`：`KL_EXIT_INIT_ERROR 254` / `KL_EXIT_MAIN_ERROR 253` / `KL_EXIT_TEST_FAILED 252`；
- `src/runtime/load_module.c`：`kl_run_init` 异常路径置 `_init_failed`，新增 `kl_has_init_error()`（声明在 `modobj.h`）；
- `src/runtime/vm.c` `run_main`：init 标志 → 254（无 `main` 时也检查），`main` 未捕获异常 → 253，init 优先于 main；
- `src/runtime/run_test.c`：init 标志 → 254；用例失败 → 固定 252；
- 255 无需改：koalac 所有错误路径已 `return -1`（即 255），驱动透传；
- 27 个期望 panic 的存量用例 RUN 行加 `not`（含 `test_shift_traceback.kl`，兑现 2026-11-06 预告）；新增 `test_exit_code_{init,main,test,compile}.kl` 四个回归用例。

边界：spawn 的 G 自身未捕获错误不影响退出码（对齐 Python 线程）；顶层 panic 后 `main()` 是否仍执行维持既有行为（只改退出码，不改控制流）。

</details>

<details>
<summary><b>🧪 验证</b></summary>

- 实测退出码：顶层 panic 254、main panic 253、`--test` 失败 252、`--test` 全过 0、`--test` 下 init panic 254、正常 0、`sys.exit(3)` 3、编译错误 255、模块加载失败 255、JIT（threshold=1）main 253 / init 254、spawn G 未捕获错误 0；
- 退出码断言按 lit 层 `sh` 比对 `$?` 落地（`sh -c 'koala "$1" >/dev/null 2>&1; test $? -eq N' _ %s`）；
- 三套全量回归（2026-12-27）：debug lit 782 过 / 3 unsupported / 0 失败、ctest 18/18；release lit 782 / 3 / 0、ctest 18/18；asan lit 782 / 3 / 0、ctest 17/17；三脚本退出码均 0。

</details>

<details>
<summary><b>📌 裁定（项 2）</b></summary>

用户裁定（2026-12-27）：**main 没有返回值**，不支持 `func main() int` 作为退出码通道（曾考虑 C/Go 血统方案，否决）。主动指定退出码只有 `sys.exit(code)` 一条通道；未捕获异常按失败类别退出（254/253/252/255）。

</details>

<details>
<summary><b>🚧 已知限制</b></summary>

裁定为语言规范层面：当前编译器**未强制** `main` 签名约束，`func main() int` 仍可编译、返回值被丢弃（与「无返回值通道」语义一致，不影响退出码）。如需编译期拒绝非 void `main`，另行立项。

</details>