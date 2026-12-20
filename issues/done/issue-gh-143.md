# gh-143. kldb：等 dbg.lock 未进 GC 安全点，多线程提示符触发 GC 死锁

← 返回 [问题索引](../issues.summary.md)

- [x] 已修复（2026-12-20）：`dbg_lock_acquire` 先 trylock 自旋 100 次，仍失败则 `kl_enter_safepoint` 后阻塞取锁、取锁后 `kl_leave_safepoint`，等锁线程计入安全点，GC 可凑齐人数
- [x] 已补测试：`test_debug_v2_gc.kl`（T4/T1 双 RUN，忙循环协程 + `KOALA_GC_MAX=512K` + 600 条分配命令，`timeout 30` 包裹）；修复前卡死、修复后通过

---

### 详细描述

<details>
<summary>🐛 现象</summary>

`KOALA_THREADS=4` + 一个后台忙循环协程，停住后连续执行命令，处理到第 146/3000 条就永久卡死（`timeout` 退出码 124）。对照组 `KOALA_THREADS=4` 但**无**后台协程时，3000 条全部处理完、正常退出（退出码 0）。

gdb 线程栈（三角死锁）：

| 线程 | 栈顶关键帧 | 状态 |
|---|---|---|
| 提示符持有者 | `dbg_prompt`(debug.c:1652) → `dbg_run_callback`(1506) → Koala 循环 → `_str_getitem` → `new_nstr` → `gc_alloc_block` → `gc_refill` → `gc_collect` → `pthread_cond_wait(gc.done_cond)` | 持有 `dbg.lock`，命令解析分配字符串触发 GC，等 GC 完成 |
| spin 协程 | `_eval_frame`(eval.c:258) → `kl_debug_at_insn`(debug.c:1714) → `pthread_mutex_lock(dbg.lock)` → futex_wait | 阻塞在 `dbg.lock`，不在安全点 |
| GC 线程 | `gc_thread_main` → `gc_wait_stopped` → futex_wait(`gc.nstopped`) | stop-the-world 后等 4 个 mutator 都到安全点 |

</details>

<details>
<summary>🧪 最小复现</summary>

```koala
import "std/co"
var sink = 0
var started = false
func spin() {
    started = true
    var i = 0
    while i < 100000000 { sink += i; i += 1 }   // 不让出，占住另一个 P
}
func work(n int) int { let x = n * 2; return x }
func main() {
    co.spawn[any](spin)
    var w = 0
    while started == false && w < 200000 { co.yield_now(); w += 1 }
    let r = work(21)        // b work 停在这里
    print("result:", r)
}
```

命令喂入：`b work` / `c` / 3000×`p 1+1` / `c`（`p` 不支持表达式，但字符串解析照样分配）。
运行：`KOALA_THREADS=4 KOALA_GC_MAX=512K koala --debug repro.kl < cmds`（`KOALA_GC_MAX` 调小迫使 GC 在提示符期间触发）。

</details>

<details>
<summary>🔍 根因</summary>

`kl_debug_at_insn` 在 debug.c:1714 用裸 `pthread_mutex_lock(&dbg.lock)` 阻塞。阻塞期间该线程没有进入 GC 安全点（`kl_enter_safepoint`），GC 的 `gc_wait_stopped(kl_p_count())` 永远凑不齐人数。

死锁环：提示符线程持 `dbg.lock` 并等 GC → GC 等 spin 线程进安全点 → spin 线程等 `dbg.lock`（被提示符线程持有）。

与命令循环用 C 还是 Koala 无关：v1 C 循环执行 `p` 时同样分配、同样触发；Koala 循环每条命令都分配，更易撞上。属调试锁与 GC 的根本冲突。

</details>

---

### 修复方案

<details>
<summary>🛠 建议修法</summary>

把 debug.c:1714 的裸阻塞换成安全点感知的取锁，并加短自旋避免每条指令一次 futex 系统调用：

- 先 `pthread_mutex_trylock` 自旋约 100 次（每次之间 CPU pause）；
- 仍失败则 `kl_enter_safepoint()` 后阻塞 `pthread_mutex_lock`，取锁后 `kl_leave_safepoint()`（其内部 poll：若 GC 仍在跑则在此停住）。

无竞争走 trylock 快路径，行为不变；长时间等待（提示符等输入）才进安全点，GC 能凑齐人数。与仓库既有约定一致（`fs.c` read / `os.c` waitpid / `time.c` nanosleep / `socket.c` getaddrinfo / `co_p.c` 空闲均 enter/leave 包裹阻塞）。只改取锁一处，`dbg.lock` 语义与 v1/v2 循环不动。

影响文件：`src/runtime/debug.c`。

</details>

<details>
<summary>🧪 建议新增测试</summary>

`test/test-run/test_debug_v2_gc.kl`：`KOALA_THREADS=4`、后台忙循环协程、`KOALA_GC_MAX=512K`，停住后喂入足量分配命令再 `c`，RUN 行用 `timeout` 包裹，死锁时失败而非挂起套件（参照 `test_debug_co.kl` 有界轮询）。修复前超时失败，修复后通过。另跑全量 lit + `ctest -R '^c_'` + 全部 `test_debug_*`（`KOALA_THREADS=1/4`）。

</details>

<details>
<summary>✅ 已实施</summary>

`src/runtime/debug.c`：新增 `dbg_spin_hint`（x86 pause / arm yield，其余空操作）与 `dbg_lock_acquire`（trylock 自旋 100 次 → `kl_enter_safepoint` → 阻塞 `pthread_mutex_lock` → `kl_leave_safepoint`），`kl_debug_at_insn` 改调用它；`#include "safepoint.h"`。`dbg.lock` 语义与 v1/v2 循环不变。

</details>

<details>
<summary>🧪 验证</summary>

- 复现脚本修复前卡在 146/3000（gdb 确证三角死锁），修复后 3000 条全处理、`result: 42`。
- 新增 `test_debug_v2_gc.kl` T4/T1 均过；全部 `test_debug_*` 在 `KOALA_THREADS=1/4` 下各 18/18。
- 全量 lit 729 过 + 1 unsupported（730 发现）；`ctest -R '^c_'` 16/16。

</details>

<details>
<summary>⚠️ 已知限制</summary>

自旋次数 100 为经验值：debug profile 每条指令取锁，短竞争走 trylock 快路径避免每指令一次 futex；长等待（提示符阻塞输入）才进安全点。输入阻塞本身已安全（`os.RawReader.read`/`fs.read` 均 enter/leave 安全点）。v1 C 循环 `fgets` 无安全点会拖住 GC 到输入一行，属遗留、随循环迁移 Koala 自然消除。

</details>

<details>
<summary>🔗 关联</summary>

- [gh-141](../issue-gh-141.md)：kldb v2 主循环迁移；本死锁在其多线程调试时暴露，属调试锁与 GC 的根本冲突，非 Koala 循环独有。
- GitHub: zhuguangxiang/koala-lang#143。

</details>