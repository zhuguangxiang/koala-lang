# 169. `p` 求值期间其他线程的 G 未被冻结（in_eval 在取锁前全局快返回）

→ [返回索引](../issues.summary.md)

- [x] 定位根因：`in_eval` 在取锁之前检查，求值窗口内所有线程的 G 都快返回继续执行
- [x] 修复：快返回限定求值线程（`in_eval` + `eval_tid`），其他线程照常取锁阻塞
- [x] 回归用例：`test_debug_co.kl`（`KOALA_THREADS=1/4` 双 RUN，求值内 spawn 的 G 必须冻结到 `c`）
- [x] 已知限制文档化（`docs/koala_debug.md` §4.4）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

多协程调试（`KOALA_THREADS>1`）时，`p <对象>` 触发 `to_str` 求值期间程序并未
完全冻结：求值窗口内**新到达钩子**的 G（典型：求值代码 spawn 出的协程）会
快返回继续执行，输出插进调试器打印之前。与「停住即 stop-the-world」的语义
不符。单线程（默认）不受影响。

注意：停止点之前就已到达钩子的 G 不受此窗口影响——它们已阻塞在
`pthread_mutex_lock` 上，不会重新检查 `in_eval`；只有求值期间新进入钩子的
G 才走快返回路径。

</details>

<details>
<summary>🔍 根因</summary>

`kl_debug_at_insn`（`src/runtime/debug.c`）的重入守卫在**取全局锁之前**：

```c
if (dbg.in_eval) return;   /* 旧代码：所有线程一律快返回 */
pthread_mutex_lock(&dbg.lock);
```

`in_eval` 是全局标志，求值线程持锁期间其他线程的 G 也命中快返回，绕过锁
继续执行。注释声称「other Gs block at the hook」，实际只对求值开始前已
阻塞的 G 成立。状态安全无虞（所有调试器状态变更仍在锁内），仅破坏冻结语义。

</details>

<details>
<summary>🧪 最小复现</summary>

`Gate.to_str` 在求值内 spawn 一个打印协程，再跑一段不 yield 的耗时循环：

```kl
class Gate : ToString {
    func to_str() str {
        co.spawn[any](chatter)      /* chatter: print("B-LINE") */
        for i in range(0, 200000) { sink += i }
        return "GATE-OPEN"
    }
}
```

在 worker 断点处 `p gate`：修复前 `KOALA_THREADS=4` 下 `B-LINE` 插进
`GATE-OPEN` 之前（已实测复现）；修复后 `B-LINE` 必然在 `c` 之后。
即 `test/test-run/test_debug_co.kl`。

</details>

---

### 修复方案

<details>
<summary>✅ 已实施</summary>

快返回限定**求值所在**线程（`DebugContext` 新增 `pthread_t eval_tid`）：

```c
if (dbg.in_eval && pthread_equal(pthread_self(), dbg.eval_tid)) return;
```

- 求值线程自己（持锁）必须快返回，否则自死锁；
- 求值代码若 yield，同线程被调度的其他 G 也只能放行——不能阻塞本线程
  已持有的锁（非递归 mutex）；
- 其他线程的 G 落入取锁路径阻塞，求值期间保持冻结。

字段用普通 int/`pthread_t`（非原子）即可：其他线程读到陈旧值只会多走一次
取锁（阻塞或正确放行），绝不会错误快返回——`eval_tid` 永不等于其他线程
的 tid；求值线程读自己的写，天然一致。`dbg_print_value` 在 `kl_call_slot`
前置 `eval_tid = pthread_self(); in_eval = 1`，返回后清零。

</details>

<details>
<summary>⚠️ 已知限制</summary>

- `p` 求值执行的 koala 代码若 spawn 新协程并**等待其结果**（get/join），
  新 G 在钩子处阻塞等锁、求值永远等不到结果（死锁）。调试时不要在
  `to_str` 里做跨协程同步（已写入 `docs/koala_debug.md` §4.4）。
- 求值中 yield 后同线程被调度的 G 只能放行（见上），冻结粒度是线程级。

</details>

<details>
<summary>🧪 验证</summary>

- 修复前：`test_debug_co.kl` 场景在 `KOALA_THREADS=4` 实测复现 `B-LINE`
  抢在 `GATE-OPEN` 之前；
- 修复后：同场景 1/4 线程手动各 10+ 次全部顺序正确；lit 用例常规 10/10、
  8 核满载下 6/6 通过；
- 全量回归：lit 714/714 + C 16/16（含 9 个 test_debug_*）。

</details>
