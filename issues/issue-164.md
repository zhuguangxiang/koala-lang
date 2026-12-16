# 164. CMS 压测偶发 `gc_mark` 断言：新建调用帧残留旧引用被当作 GC 根

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [x] 复现：gdb 循环捕获，worker 2 第 64 次失败，两次现场一致
- [x] 定位：标记来源为 Root（`gc_mark_stack` 扫描 VM 栈下标 12）
- [x] 根因：新建调用帧未清理非参数 locals 与出参区，残留旧引用被当作根（VM 栈帧初始化问题，非 CMS 算法问题）
- [x] 回归用例（普通调用）：`test/test-c/test_vm_frame_init.c`（`c_vm_frame_init`），修复前 2/5 失败、修复后 5/5 通过
- [x] 修复（普通调用）：`_new_frame()` 清理新纳入扫描范围的槽
- [x] 验收（普通调用）：原失败配置 gdb 下 5 × 1000 = 5000 次全部通过
- [ ] 尾调用路径：`OP_TAIL_CALL`、`kl_jit_tail_call()` 帧变大时未清理（暂缓，回归用例已移除）
- [ ] JIT 直接调用路径：`emit_direct_call`、`emit_self_call` 未清理
- [ ] `_incr_stack_top` 路径：`kl_call_slot()` 推高 `stack_top` 后扫描上界扩大，`[top + M, top + 2M)` 未清理（P1-A，10C 统一 Review 发现）
- [ ] 回归用例（尾调用、JIT 直接调用）
- [ ] 加强验收：E4 完整矩阵、E1–E3 全量回归（Debug / Release / ASAN）
- [ ] 测试脚本：`./test-debug.sh` 在 C 测试失败时仍返回 0

---

### 详细描述

---

<details>

<summary>🔍 现象</summary>

10C.6 最终 E4 复验（`test/stress/gc_cms_stress.sh 100 10000`，Debug 构建）在第 11 次 `KOALA_GC=cms KOALA_THREADS=2 KOALA_JIT=0` 运行时 abort（rc=134）：

```text
124434
koala: src/runtime/gc.c:528: gc_mark: Assertion `hdr->color != 0' failed.
```

只输出了第一个任务结果，其余任务运行中崩溃。

**已确认**：普通标记路径（非 VERIFY，`gc_verify_mode` 在断言前已分流）观察到颜色为 0 的块头。

**已确认（2026-12-16，见下方「现场与根因」）**：颜色 0 来自 Sweep 已释放的小对象（payload 为 `0xDB`），由 VM 栈残留引用作为根被标记。首次失败时列出的候选来源如下（保留作历史记录）：

| 来源 | 位置 |
|---|---|
| Sweep 释放小对象，置 FREE 并填 `0xDB` | `src/runtime/gc.c:485-490` |
| 分配 slot 时整块清零，颜色写入前被观察 | `src/runtime/gcspan.c:245`，颜色在 `gc.c:328/333` 写入 |
| 错误指针被当作 GC 对象 | — |
| 对象头被破坏 | — |

拿到现场后，可用 payload 是否为 `0xDB` 区分“已释放”和“刚分配未初始化”。

</details>

<details>

<summary>🧪 定向复现结果</summary>

第一轮定向复现脚本**只检查退出码**（未核对计算结果、`cms ok`、`cms_cycles`，ASAN 关闭了泄漏检测），因此下表只能说明“未观察到异常退出”，不是完整正确性验证。

| 分类 | 构建 | GC | 线程 | JIT | 次数 | 结果 |
|---|---|---|---:|---|---:|---|
| 原始失败配置 | Debug | CMS | 2 | 关闭 | 2000 | 无异常退出 |
| 对照 | Debug | FULL | 2 | 关闭 | 500 | 无异常退出 |
| 对照 | Debug | CMS | 1 | 关闭 | 500 | 无异常退出 |
| 对照 | Debug | CMS | 4 | 关闭 | 500 | 无异常退出 |
| 对照 | Debug | CMS | 2 | 默认 | 500 | 无异常退出 |
| 对照 | ASAN（`detect_leaks=0`） | CMS | 2 | 关闭 | 1000 | 无异常退出 |

原始失败配置只定向跑了 2000 次，对照组不计入它的复现概率。10C.5 时 E4 脚本 1200 次也全部通过。原失败未保留 core：`ulimit -c` 为 0，系统 `core_pattern` 交给 apport，且无权限修改，后续改用 gdb 批处理循环捕获现场。

</details>

<details>

<summary>📎 复现命令与日志</summary>

```bash
source env.sh
env KOALA_GC=cms KOALA_THREADS=2 KOALA_JIT=0 timeout 60 \
  ./build/debug/bin/koala test/test-run/test_gc_cms_class.kl
```

原始失败日志：`/tmp/gc_cms_stress/p2_nojit_11.log`（临时目录，可能丢失；内容已摘录在上方）。

</details>

<details>

<summary>🎯 现场与根因（2026-12-16）</summary>

**库路径**：`env.sh` 把 `~/.local/lib` 加进 `LD_LIBRARY_PATH`，此前测试实际加载旧安装库；`test/stress/gc_cms_stress.sh` 与捕获脚本已固定加载被测程序旁的 `libkoala.so`，本次确认为 `build/debug/lib/libkoala.so`。

| 项 | 值 |
|---|---|
| GC 阶段 | `GC_MARK_ROOTS`（CMS 第 40 轮 STW-1） |
| 失效对象 | 32 字节小对象，颜色 0，payload 为 `0xDB`（已释放 slot） |
| 失效栈槽 | 下标 12，引用 tag，指向该已释放对象 |
| 扫描上界 | `stack_top`(13) + `max_call_args`(4) = 17 |

| 帧 | locals 范围 | nlocals | max_call_args |
|---|---|---:|---:|
| 模块初始化 | [0, 4) | 4 | 5 |
| 执行 `OP_PRINT` 的帧 | [4, 8) | 4 | 4 |
| `write_str` 被调帧 | [8, 13) | 5 | 4 |

主线程停在 `eval.c:186` 函数入口 safepoint，帧尚未执行指令。

**根因链**：

1. `kl_call_code()` 只复制 2 个参数到 locals[8..9]，locals[10..12] 残留旧值。
2. 入口 safepoint 被 GC 停住。
3. `gc_mark_stack()` 扫描 `[stack_base, stack_top + max_call_args)`，把下标 12 的旧引用当作根。
4. 该对象在之前某轮因不在扫描范围内已被回收。
5. 标记到已释放 slot，触发 `hdr->color != 0`。

出参区（下标 13–16）同样可能残留旧值。FULL 模式扫描同一段栈，理论上同样受影响。

**最小复现思路**：深层调用在高处栈槽留下引用并返回 → GC 回收 → 调用 `nlocals > nargs` 的函数，在其入口 safepoint 由另一线程发起回收。

</details>

---

### 修复方案

---

<details>

<summary>🛠️ 方案（初始排查计划，已完成定位）</summary>

1. 提高复现率：同配置高次数循环，失败时保留 core（`ulimit -c unlimited` + 本地 core_pattern）或在 gdb 下循环运行。
2. 优先排查：协程结束 / 结果交接与 CMS 周期重叠时的根集；新黑对象 NB 登记与 Remark 强制扫描；WB/NB 是否残留上一周期引用；Sweep 是否回收仍可达对象。
3. 禁止：删除或放宽断言、跳过颜色 0 对象、关闭 CMS 或强制 FULL 规避。

</details>

<details>

<summary>✅ 已实施：普通调用建帧清理（2026-12-16）</summary>

**不变量**：GC 扫描 `[stack_base, stack_top + 最内层帧 max_call_args)`。槽离开扫描范围后，其引用对象可被正确回收；槽重新进入范围前必须为 nil。

**实现**：`src/runtime/eval.c` 的 `_new_frame()` 在推高 `stack_top` 前，`memset` 清零 `[旧上界, 新上界)`：

- 旧上界 = `stack_top` + 调用者 `max_call_args`（无调用帧时为 `stack_top`）
- 新上界 = `stack_top` + 被调者 `nlocals + max_call_args`
- 旧上界以下不动：`OP_CALL` / `kl_jit_call_helper` 以 `kl_call_code(fn, NULL, 0)` 原地传参，参数已在调用者出参区内

**验证**：

| 检查 | 结果 |
|---|---|
| `c_vm_frame_init` | 修复前 2/5 失败，修复后 5/5 通过 |
| lit 回归（Debug） | 697 / 697 通过 |
| 原失败配置 gdb 循环（CMS、2 线程、JIT=0） | 5 × 1000 = 5000 次通过，确认加载 `build/debug/lib/libkoala.so` |

</details>

<details>

<summary>❌ 已废弃：按 `nargs` 清理（`vm_frame_clear`）</summary>

在 `kl_call_code()` 复制参数后清零 `[locals + nargs, locals + nlocals + max_call_args)`，并接入两条尾调用路径。

失败原因：`OP_CALL` 与 `kl_jit_call_helper` 原地传参时调用 `kl_call_code(fn, NULL, 0)`，`nargs` 只表示"需复制的个数"。清零从 `locals[0]` 开始，把 `self` 与实参清成 nil。`std/sys` 模块初始化时构造函数执行 `OP_SET_FIELD`（`vm_ops.h:626`），触发：

```text
include/runtime/object.h:314: to_obj: Assertion `((v)->tag > (64 + 1))' failed.
```

gdb 验收 5/5 第 1 次即失败。白盒测试只覆盖复制传参，未发现。该函数已删除。

</details>

<details>

<summary>⏳ 剩余工作</summary>

**1. 尾调用路径（暂缓）**

`include/runtime/vm_ops.h` 的 `OP_TAIL_CALL` 与 `src/runtime/eval.c` 的 `kl_jit_tail_call()` 复用当前帧，不经过 `_new_frame()`。帧变大时扫描上界升高，新纳入的槽未清理。建议在更新帧大小前清零 `[旧帧 locals + 旧 nlocals + 旧 max_call_args, 新 locals + 新 nlocals + 新 max_call_args)`；参数经 `memmove` 位于 `locals[0..nargs)`，在旧上界以下。对应白盒用例已从 `test_vm_frame_init.c` 移除，修复时重新加回。自尾调用（`flg == 0`）不扩大帧，不受影响。

**2. JIT 直接调用路径**

`src/jit/jit.c` 的 `emit_direct_call` 与 `emit_self_call` 内联建帧，不经过 `_new_frame()`，需要生成等价的清零指令。需要 JIT 专项白盒用例，并对比修复前后调用性能。

**3. `_incr_stack_top` 路径（P1-A，10C 统一 Review 发现）**

`include/runtime/abstract.h` 的 `kl_call_slot()` 在 `ks->cf` 存在时先执行 `_incr_stack_top(ks)`（`stack_top += M`，M 为当前帧 `max_call_args`）。`gc_mark_stack` 的上界是 `stack_top + ks->cf->code->cs.max_call_args`，于是从 `top + M` 升到 `top + 2M`（top 为调用前的 `stack_top`），`[top + M, top + 2M)` 新进入扫描范围却未清理：

- 被调为 CFUNC：不经过 `_new_frame()`，C 函数内分配触发回收时，GC 扫到残留旧引用。
- 被调为 Koala 函数：`_new_frame()` 以 `stack_top + M`（已推高后）为旧上界，同样不清理这一段。
- 触发面广：比较、哈希、迭代等 C 代码经 `kl_call_slot` 回调都会走到。

建议在 `_incr_stack_top` 推高后清零 `[top + M, top + 2M)`，或统一抽取"扫描上界升高时清理新增区间"的辅助函数，供 `_new_frame`、`_incr_stack_top`、尾调用共用。需新增白盒用例：预填旧引用后经 `kl_call_slot` 调用 CFUNC，在 C 函数内检查该区间为 nil。

**4. 加强验收**

- E4 完整矩阵（含 JIT、4 线程、`KOALA_JIT_THRESHOLD=1`、`KOALA_GC_MAX`、ASAN）
- E1–E3 全量回归：`./test-debug.sh`、`./test-release.sh`、`./test-asan.sh`
- 全程确认加载当前构建的 `libkoala.so`

**5. 验收流程注意事项**

- `./test-debug.sh` 在 C 测试失败（`FAILED: [code=8]`）时仍返回 0，结果需看日志。
- 验收期间不得重新编译：曾因 `./test-debug.sh` 重链接 `koala`，捕获脚本报 `No such file or directory` 而误判 5/5 失败。
- 后台循环需 `setsid` 启动，否则会被工具超时一起终止。

**6. 关联问题**

`kl_call_intf()` 未预留出参区见 [issue 165](issue-165.md)，单独修复验证。

</details>
