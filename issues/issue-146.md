# 146. `sys.stdout`/`sys.stderr` 的 BufWriter 退出时不 flush：未刷输出丢失

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复（已实证）：正常退出与 `sys.exit` 均不 flush Koala 层缓冲，`write_str` 后未 `flush` 的内容丢失；与 fast-exit（issue-145）无关，完整释放路径同样丢失

---

### 详细描述

<details>
<summary><b>📌 现象</b></summary>

- `sys.stdout.write_str(...)` 写入后不手动 `flush()`，程序结束时该内容**不会输出**。
- `sys.exit(n)` 路径同样丢失。
- 该行为在完整退出释放（默认路径）下同样存在，是**既有问题**，不是 fast-exit 引入的。

</details>

<details>
<summary><b>🔬 最小复现</b></summary>

```bash
# 无输出（内容留在 BufWriter 缓冲区里随进程消失）
koala -e 'import "std/sys"; sys.stdout.write_str("hello")'

# 有输出
koala -e 'import "std/sys"; sys.stdout.write_str("hello"); sys.stdout.flush()'

# sys.exit 路径同样无输出
koala -e 'import "std/sys"; sys.stdout.write_str("hello"); sys.exit(0)'
```

2026-12-08 于 release 构建实证（完整释放路径亦复现）。

</details>

<details>
<summary><b>🧩 根因</b></summary>

- `libs/std/sys/__sys__.kl`：`pub var stdout = io.BufWriter(os.RawWriter(1))`，
  `stderr` 同理，是 **Koala 堆对象**，自带用户态缓冲区。
- 正常退出路径 `koala_finalize`（`src/runtime/vm.c`）没有任何代码 flush 这两个
  BufWriter；所有类型的 `_free` 钩子也不做 flush（已逐一核对）。
- `sys.exit`（`src/modules/sys.c` 的 `sys_exit`）直接调 libc `exit(code)`，
  连 `koala_finalize` 都不走。
- C `print` 走 libc stdio，`exit()` 会 flush，所以 `print` 不受影响；
  只有 Koala 层 BufWriter 的缓冲会丢。

</details>

<details>
<summary><b>⚠️ 影响与关联</b></summary>

- 与 Go/Python 的语义差异：Python 退出时会 flush `sys.stdout`；Go 的
  `os.Stdout` 无缓冲所以无此问题。Koala 用户容易按 Python 直觉踩坑。
- 与 issue-139（多线程 `print` 共享 `sys.stdout` 无锁）相关：退出 flush 必须
  在所有 G 停止之后做，避免与并发写竞争。
- 与 issue-145 的 fast-exit 相关：fast-exit 跳过 `_free` 钩子；将来若把 flush
  挂进释放钩子，fast-exit 路径必须**显式**补 flush，不能依赖钩子。
- issue-6 的机制 B（`write_str` 未 flush 遇 panic 丢失）与本条同根因；
  issue-6 已于 2026-12-29 暂缓（panic/退出路径执行 Koala flush 的 GC/重入风险），
  本条保持 open。

</details>

---

### 修复方案

<details>
<summary><b>🛠 候选方案（待讨论）</b></summary>

- [ ] 在 `koala_finalize` 停线程之后（fast-exit 与完整路径共同的前缀），若
  `std/sys` 模块已加载，则取其 `stdout`/`stderr` 对象调用 `flush` 槽位；
  异常只报告不中断退出。
- [ ] `sys_exit` 在 `exit(code)` 前做同样的 flush（或改为走统一的退出收尾）。
- [ ] 回归用例：`write_str` 不 flush 正常退出 / `sys.exit` 退出，两种退出模式
  （fast/full）下输出都必须完整。

</details>