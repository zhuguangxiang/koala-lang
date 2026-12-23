# gh-151. cms 退出挂起：在途异步周期停世界握手与 gc_fini_fast join 死锁

← 返回 [问题索引](../issues.summary.md)

- [x] 定位根因：gdb 双线程栈坐实——主线程 koala_finalize→gc_fini→gc_fini_fast→pthread_join；GC 线程 gc_thread_main 内联 gc_cms_collect→gc_wait_stopped 的 futex_wait(&gc.nstopped)
- [x] 机理：末次异步 kick 的周期退出时仍在途需 STW 握手，但 pthread_join 不入安全点、kl_m_stop 已抵消 worker 已停计数，nstopped 凑不齐 P 数；quit 仅在循环开头检查救不了周期中途
- [x] 修复：新增公开 gc_quiesce()，koala_finalize 在 kl_m_stop 之前排空在途请求（关触发门 + kl_enter_safepoint 计入已停 + 等 done==requests + leave_safepoint）
- [x] 回归：C 白盒 test_gc_quiesce_drain（7 断言，确定性编排 GC 线程阻塞→quiesce 解锁）+ lit test_gc_cms_exit_inflight.kl（THREADS=1/4 端到端退出）
- [x] 验证：复现循环 debug ×150 = 0 挂起（修复前约 1/40）；三套全绿 lit 738/0/1、C 18/18·18/18·17/17、cms 白盒 debug/asan 188·release 175（各 +7）
- [x] 压力门槛 all 40 = 0/720（三 profile 各基线 0/160 + 随机 0/80）+ cms≡stw 6/6 SAME（sum=95769750）
- [x] 5.3 基准矩阵重跑（B 组参数修正：512K→BENCH_LIVE=500、2M→8000，原 20000 超 max OOM 是配置错）26 运行全过 0 挂起；曲线/回退率/吞吐回填设计 §11.2.1 + 留档 test/test-bench/gc/results-5.3.md，gh-146 5.3 标记完成

---

### 详细描述

<details>
<summary>🐞 现象</summary>

5.3 基准矩阵首个运行暴露：`gc_pause_heap.kl`（release/cms/MAX=64M/THREADS=1/LIVE=10000/ROUNDS=400）负载完整跑完——stdout 含终态输出与 sentinel「pause heap ok」、stats 正常（20 周期、0 回退、stw1 累计 0.890ms、stw2 累计 0.279ms，真并发周期形态正确）——但进程不退出：主线程与 GC 线程（共 2 线程）均停在 `futex_do_wait`，0% CPU。

- 低概率时序竞态：复现循环约 1/40（60 次中 run 17 rc=124；gdb 下第 31 次捕获）。
- 仅 cms 纯触发式并发周期 + 无显式 gc.collect 触发；压力脚本负载都带显式 `gc.collect()`（同步全量）且小堆回退主导，退出前通常已 done==requests，故从未捕获。
- stw 单 P 直接在调用线程回收，无异步周期，不受影响。

</details>

<details>
<summary>🔍 根因</summary>

gdb 双线程栈（`/tmp/hang_gdb_31.txt`）：

- Thread 1：`koala_finalize → gc_fini → gc_fini_fast → __pthread_clockjoin_ex`（等 GC 线程退出）。
- Thread 2：`gc_thread_main → syscall`（裸 futex，即 `gc_wait_stopped` 的 `futex_wait(&gc.nstopped, cur)`，release 内联；非 `pthread_cond_wait`，排除 idle 等 kick）。

机理：

- `gc_cms_kick` 异步，负载最后一批分配可能发起新周期，main 随即返回。该周期在退出时仍在途（STW-1/CO_MARK 阶段，后续还需停世界）。
- `gc_wait_stopped(kl_p_count())` 等 `nstopped` 达到 P 数；但 `koala_finalize` 的 `pthread_join` 不进入安全点，主线程不计入 `nstopped`。
- `kl_m_stop` 已对每个 worker 调 `kl_leave_safepoint` 抵消其已停计数 → `nstopped` 永远凑不齐 `nprocs`。
- `quit` 只在 `gc_thread_main` 循环开头检查；`gc_co_sweep` 注释「quit 不打断，周期跑完」的前提是还能再停一次世界，周期中途的 `gc_wait_stopped` 不复检 quit → 死锁。
- 与 gh-150 的 `kl_g_claim_try` 重构无关（仅涉栈认领，不涉请求/退出/安全点协议）。

</details>

<details>
<summary>🧪 最小复现</summary>

```bash
source env.sh
export LD_LIBRARY_PATH="$PWD/build/release/lib:$PWD/test/test_pkg"
BENCH_LIVE=10000 BENCH_ROUNDS=400 KOALA_GC_MODE=cms KOALA_GC_DEBUG=stats \
  KOALA_GC_MAX=64M KOALA_GC_PERCENT=100 KOALA_THREADS=1 \
  build/release/bin/koala test/test-bench/gc/gc_pause_heap.kl
# 打印 "pause heap ok" 后低概率挂住不退出（约 1/40，需重复跑）
```

gdb 定位（yama ptrace_scope=1 只允许 tracing 子进程，故直接在 gdb 下启动）：
`timeout -s INT 12 gdb -nx -batch -ex 'handle SIGSEGV nostop noprint pass' -ex run -ex 'thread apply all bt' --args build/release/bin/koala ...`（SIGSEGV 须 pass，GC 用 poll page fault 作安全点）。

</details>

---

### 修复方案

<details>
<summary>🛠 修复</summary>

新增公开 `gc_quiesce()`（include/runtime/gc.h 声明、src/runtime/gc_cms.c 定义），`koala_finalize`（src/runtime/vm.c）在 `kl_m_stop` **之前**调用：

1. `gc.stopped` 已置则直接返回（幂等）。
2. 持 `gc.lock`，`gate_open=0` 关触发门（排空期间不再接受新触发）。
3. 若 `done < requests`：`kl_enter_safepoint()` 计入已停 → `while (done < requests) pthread_cond_wait(&gc.done_cond)` → `leave_safepoint()`。
4. 释放 `gc.lock`。

正确性：调用点在 `kl_m_stop` 之前，空闲 worker 仍在 `idle_wait` 内 `kl_enter_safepoint` 计入已停（co_p.c:187），已退出 worker 也计入（co_m.c:47）；主线程加入即凑齐 `nprocs`，在途周期的 STW-1/STW-2 握手得以完成，周期跑完发布 done。此后 `done==requests`，`gc_fini_fast` 的 join 见到 GC 线程 idle，`GC_DONE` 断言自然成立。

设计修订：§9.3 原「gc_quiesce 语义并入 gc_fini_fast」不成立——`gc_fini_fast` 在 `kl_m_stop` 之后运行，worker 计数已抵消，无法再凑齐停世界。drain 必须前置于调度器拆除，故独立成公开 `gc_quiesce`，由 vm.c 在 `kl_m_stop` 前调用。

</details>

<details>
<summary>✅ 验证</summary>

- 复现循环 debug ×150 = **0 挂起**（修复前约 1/40）。
- C 白盒 `test_gc_quiesce_drain`（test/test-c/test_gc_cms.c，7 断言）：① 空闲 drain  nothing、关触发门；② kick 注册一个请求（GC 线程阻塞 gc_wait_stopped，唯一 mutator 未停）；③ quiesce 入安全点解锁、等 done==requests、回 GC_DONE、调用者离开安全点（nstopped==0）；④ gc_fini_fast 后幂等 no-op。确定性编排，不依赖时序概率。
- lit `test_gc_cms_exit_inflight.kl`（THREADS=1/4）：纯触发并发周期后正常退出，sentinel 校验。
- 三套全绿：lit debug/release/asan 738 pass/0 fail/1 unsupported；C 18/18·18/18·17/17；cms 白盒 debug/asan 188/188、release 175/175（各 +7）。

</details>