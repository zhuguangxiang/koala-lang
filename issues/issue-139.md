# 139. 多线程 `print` 共享 `sys.stdout` 无锁：输出重复 / 丢失

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复：MT 下 `print` 经共享 `sys.stdout`（`io.BufWriter`）无锁，`write_str(s)+flush()` 非原子，并发输出交错 / 重复 / 丢失（最小复现待固化）
- [ ] 修复：Rust 式全局 stdout G-锁，在 `do_print` 把 `write_str(s)+flush()` 包成原子单元
- [ ] 测试：`KOALA_THREADS=1..8` 并发 `print`，断言行数 / 内容完整、无重复无丢失

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

多个任务（G）并发 `print` 时，共享 `sys.stdout`（`BufWriter`）的缓冲区是无锁共享可变状态，append/flush 数据竞争 → 输出**重复 + 丢失 + 交错**。已实证（8 任务各 print 2000 行，期望 16000 行）：

| KOALA_THREADS | 实际行数 | 损坏行 |
|---|---|---|
| 1 | 16000 | 0 |
| 4 | 24603（多 8603） | 3850 |
| 8 | 23456（多 7456） | 1264 |

损坏样本：交错半行 `T 0 - 10T 0 - 10`、`TT 1 - 10`、`T T 0 - 11`；1474 个空行；重复行 `T 2 - 1826` 出现 14 次。单线程完全正常。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```kl
import "std/co"
func worker(id int) {
    for i in range(0, 2000) { print("T", id, "-", i) }
}
func main() {
    var ts = list[co.Task[any]]()
    for t in range(0, 8) { ts.append(co.spawn[any](worker, t)) }
    for t in ts { t.get() }
}
```

`KOALA_THREADS=8 koala repro.kl > out.txt`；`wc -l out.txt` ≠ 16000，`grep -vcE '^T [0-7] - [0-9]+$' out.txt` > 0。

</details>

<details>
<summary><b>🧬 根因 / 调用链</b></summary>

- `libs/std/prelude/__prelude__.kl:58 print` → `@intrinsic print_intern`（44，lower 成 `OP_PRINT`）→ `src/modules/builtin.c:23 do_print`：用 `kl_new_formatter`/`kl_fmt_result` 把**所有参数格式化成单个字符串 `s`**，再 `kl_call_intf` 调 `write_str(s)`，然后 `flush()`。
- `libs/std/sys/__sys__.kl:20 pub var stdout = io.BufWriter(os.RawWriter(1))`。临界区天然就是 `write_str(s)+flush()`。
- `BufWriter` 底层走裸 `write(1,…)`，**绕过 stdio**；`proc.c:513`/`vm.c` 的 `flockfile(stdout)` 只保护 C `FILE*`，对裸 write 无效。

</details>

<details>
<summary><b>🌐 它山之石</b></summary>

- **Rust**：全局 `Stdout { inner: Arc<ReentrantMutex<RefCell<LineWriter<StdoutRaw>>>> }`；`impl Write for Stdout::write_fmt → self.lock().write_fmt(args)`，整段格式化+写出在一次持锁内完成；`_print → print_to(args, stdout, "stdout")`。可重入（参数 `Display` 可能再 `print!`）。
- C `flockfile`、Java `synchronized PrintStream`、Go `poll.FD.writeLock`、CPython bufferedio per-object lock、.NET `SyncTextWriter`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方案（Rust 式，推荐）</b></summary>

- 给 `sys.stdout` 配一把**全局 G 级 mutex**（本轮实现的 `co.Mutex`，等待 park G 不阻塞 M）。
- 在 `do_print`（`builtin.c`）把 `write_str(s)+flush()` 用该锁包成原子单元，等价 Rust `self.lock().write_fmt(args)`。
- koala `do_print` **先格式化完 `s` 再加锁写**，格式化不在锁内 → 天然规避重入，比 Rust 更简单（无需可重入锁）。
- `builtin.c` 直接持全局 mutex 对象 / 用调度器接口即可，**不需要 `io` import `co`**。

</details>

<details>
<summary><b>❓ 待决定</b></summary>

锁的归属层：① C 侧全局锁在 `do_print`（推荐，最贴合现有链路）；② 注入 per-`BufWriter` 锁；③ `sys` 层 locking-writer 包装。约束：`io` 不得 import `co`。实现前需确认层 / 所有权。

</details>

<details>
<summary><b>⚠️ 已知限制</b></summary>

- `co.Mutex` 非递归；本方案格式化在锁外，规避重入。
- `libs/std/co/mutex.kl` 文档注释仍描述旧 M-blocking 语义，需更新为 G-park（独立小项）。

</details>

<details>
<summary><b>✅ 验证</b></summary>

`KOALA_THREADS=1..8` 并发 `print` 矩阵：行数 / 内容完整、无重复无丢失；全量 lit 685/685。

</details>