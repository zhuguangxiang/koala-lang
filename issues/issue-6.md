# 6. `panic` 写 stdout 时消息丢失

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复（2026-12-29 决定暂缓）：现象与最小复现已记录；诊断走 stderr、panic 前 flush 用户缓冲均未落地

---

### 详细描述

<details>
<summary><b>📌 现象</b></summary>

未捕获 panic 的 traceback 全部经 `printf` 写 **stdout**（与程序数据同流），导致两类问题：

- **机制 A1（污染数据）**：stdout 重定向到数据文件时，traceback 混入数据文件。
- **机制 A2（静默丢失）**：下游管道提前关闭（如 `| head -1`）时，运行时忽略
  SIGPIPE（`src/modules/os.c:1668`），traceback 写 stdout 遇 EPIPE 静默失败，
  错误信息完全丢失，stderr 上也没有任何内容。
- **机制 B（缓冲丢失）**：`sys.stdout` 是 `io.BufWriter`，`write_str` 写入后未
  `flush` 的内容在 panic 时随进程丢失（与 issue-146 的退出路径同根因）。
  `print()` 不受影响：`do_print`（`src/modules/builtin.c`）写后显式调 `flush` 槽位。

退出码（`include/koala.h`）：`main()` 内 panic → 253（`KL_EXIT_MAIN_ERROR`），
顶层代码 panic → 254（`KL_EXIT_INIT_ERROR`），`--test` 失败 → 252。

</details>

<details>
<summary><b>🔬 最小复现</b></summary>

修复前的构建上实证（2026-12）：

```bash
# A1：数据文件被 traceback 污染（out.txt 里既有 data 又有完整 Traceback/Error: boom）
koala -e 'func main(){ print("data"); panic("boom") }' > out.txt

# A2：管道提前关闭，错误静默丢失（只看到 x；stderr 为空）
koala -e 'func main(){ print("x"); panic("boom") }' | head -1

# B：write_str 未 flush 即 panic，"pending" 丢失（只见 traceback）
koala -e 'import "std/sys"; func main(){ sys.stdout.write_str("pending"); panic("boom") }'
```

对照 Python：traceback 走 stderr，A1 的 out.txt 只有 `data`，A2 的 stderr 仍能看到
`Error: boom`，B 的 `pending` 在 traceback 之前输出（Python 打印 traceback 前会
flush `sys.stdout`）。

</details>

<details>
<summary><b>🧩 根因</b></summary>

- `src/objects/excobj.c`：`print_source_line`/`print_repeated`/`print_tracebacks`/
  `print_exc_and_free` 全部 `printf`（stdout）、`fflush(stdout)`、颜色按
  `isatty(1)` 门控——诊断与数据共用一条流。
- `src/runtime/vm.c` 的 `run_main`、`src/runtime/co/co_g.c:268` 持
  `flockfile(stdout)`；`src/runtime/run_test.c` 的失败诊断同样走 stdout。
- `libs/std/sys/__sys__.kl:20`：`stdout = io.BufWriter(os.RawWriter(1))`，
  panic/退出路径都不 flush 该 Koala 层缓冲（issue-146）。
- SIGPIPE 被忽略（`src/modules/os.c:1668`，`os_native_lib_init`），EPIPE 写失败
  无任何报告，故 A2 静默丢失。

</details>

<details>
<summary><b>⚠️ 影响与关联</b></summary>

- 与 Python 语义差异：Python 诊断走 stderr，且打印 traceback/退出前 flush
  `sys.stdout`；Koala 用户按 Python 直觉使用重定向/管道时踩坑。
- issue-146（退出不 flush BufWriter）：机制 B 的同根因条目，保持 open。
- issue-139（多线程 `print` 共享 `sys.stdout` 无锁）：约束修复时 flush 的时机
  （须在所有 G 停止后，避免与并发写竞争）。
- issue-145（fast-exit 跳过 `_free` 钩子）：将来若把 flush 挂进释放钩子，
  fast-exit 路径必须显式补 flush。
- 影响面：所有未捕获 panic 场景（main/顶层/`--test` 失败诊断）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 曾尝试的方案（已验证可行，未采纳）</b></summary>

- 诊断改 `fprintf(stderr, …)`、`fflush(stderr)`、`isatty(2)`；
  `run_main`/`co_g.c` 改持 `flockfile(stderr)`。
- 打印 traceback 前与退出路径调 `kl_flush_std_streams()`：flush Koala 层
  `sys.stdout`/`sys.stderr` BufWriter + C stdio（`sys_exit` 同样补 flush）。
- 实测：A1 数据文件干净、A2 管道关闭后 stderr 仍见完整 traceback、B 的
  `pending` 先于 traceback 输出、退出路径 `write_str` 内容不再丢失。
- 代价：5 个 lit 用例 RUN 行需补 `2>&1`（诊断与数据分流后 CHECK 顺序依赖合流）。

</details>

<details>
<summary><b>🚧 决策记录（2026-12-29：暂缓）</b></summary>

- 用户决定 **issue-6 暂不修复**，仅记录现象与最小复现。
- 顾虑：flush Koala 层缓冲需在 panic/退出路径**执行 Koala 代码**（GC/重入/
  帧建立风险，关联 issue-139）；讨论中先要求不 flush `sys.stderr`，再要求
  `sys.stdout` 也不 flush，最终整体暂缓。
- 本次尝试的代码改动不采纳；issue-146 保持 open，后续单独讨论 flush 时机。

</details>