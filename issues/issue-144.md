# 144. 全 G park 死锁无检测：进程永久挂起，无诊断输出

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复（已实证）：所有 G 都 park 且无 runnable 时进程永久挂起（rc=124），无任何报错/帧打印；拟在 idle_wait 检测全 M 空闲 + 有存活 G → 报死锁并逐 G 打印调用帧后 exit(1)

---

### 详细描述

<details>
<summary>📋 现象</summary>

所有 G 都 park（互相等待、无人唤醒）时，进程**永久挂起**：无报错、无输出、不退出。旧 `sched.c` 时代有 `deadlock()` 检测与报告，M:N 重构（`proc.c`）后丢失。

实证（release，`KOALA_THREADS=2`，`timeout 5`）：`rc=124`，stdout/stderr 均为空。

</details>

<details>
<summary>🔬 最小复现</summary>

```text
import "std/co"

func hold(m co.Mutex) {
    m.lock()      # main 持锁不释放，G 永远 park 在 mutex
    m.unlock()
}

func main() {
    let m = co.Mutex()
    m.lock()
    let t = co.spawn[any](hold, m)
    t.get()       # main park 在 join → 全 G park，永久挂起
    print("unreachable")
}
```

运行：`. ./env.sh && LD_LIBRARY_PATH=$PWD/build/release/lib KOALA_THREADS=2 timeout 5 build/release/bin/koala deadlock.kl` → rc=124。

</details>

<details>
<summary>🧠 根因</summary>

`src/runtime/co/co_p.c` 的 `idle_wait()`：只在 `sched.nlive == 0` 时置 stop 退出；「G alive but none runnable it sleeps on」——10ms 一轮的 `pthread_cond_timedwait` 无限循环，没有死锁判定。全库 grep 无 deadlock 检测。

</details>

<details>
<summary>📦 参考实现（源自已删除的 up.patch，M:N 重构前快照）</summary>

旧 `sched.c` 的 `deadlock()` 在退出前逐 G 打印状态与帧；`print_frames`（拟恢复到 `src/objects/excobj.c`，`trace_here` 旁）：

```c
void print_frames(KoalaState *ks)
{
    for (CallFrame *cf = ks->cf; cf; cf = cf->back) {
        ModuleObject *mo = (ModuleObject *)cf->module;
        CodeObject *co = cf->code;
        char *funcname = co ? co->cs.name : "<unknown>";
        LineInfo *line = find_lineinfo(&mo->lineinfos, cf->pc);
        if (line) {
            fprintf(stderr, "    File \"%s\", line %d, in %s\n", line->filename, line->lineno,
                    funcname);
        } else {
            fprintf(stderr, "    [pc %04u] in %s\n", cf->pc, funcname);
        }
    }
}
```

旧测试期望（`test_deadlock.kl`，API 已变，需按 std/co 重写）：

```
// CHECK: fatal: all tasks are parked (deadlock)
// CHECK: coroutine{{.*}}wait kind ...
// CHECK-NEXT: File "{{.*}}.kl", line ..., in main
```

up.patch 其余内容（safepoint/STW、gc trigger、JIT poll、shadowstack 修复等）均已演化合入，补丁已于 2026-12-08 删除。

</details>

---

### 修复方案

<details>
<summary>🛠️ 建议方案（待讨论）</summary>

1. **检测点**：`idle_wait()` 内，当 `nidle == M 总数`（所有 M 都在 idle）且 `nlive > 0` 且无 runnable 时判死锁。阻塞在 syscall 的 M（如 `time.sleep`）不在 idle_wait 中，不会误报；需确认无其他合法「全 M 空闲但 G 将被外部唤醒」的场景（IO/timer 线程）。
2. **诊断**：持 `sched.lock` 遍历 `all_g`，逐 G 打印 state、wait kind（枚举值按现 `proc.h` 核对）+ `print_frames(ks)`，然后 `exit(1)`。
3. **print_frames** 恢复到 `excobj.c/h`（见上方参考实现）。
4. **测试**：新增 `test/test-run/test_co_deadlock.kl`（`RUN: not koala %s 2>&1 | filecheck %s`，用上方最小复现，CHECK 死锁报错与 main/hold 两帧）；另加不误报用例（`time.sleep` 后正常唤醒）。

</details>
