# 147. `10079993` 降栈引入的 ASan 回退：512K 任务栈装不下 ASan 放大的栈帧

← 返回 [问题列表](../issues.summary.md)

- [x] `c_fiber`（ctest）已修复：深递归用例拆出独立 `c_fiber_deep`（`KOALA_CO_CSTACK=2M`），ASan 下 15/15 + 1/1
- [x] `test_task_cstack_default.kl`（lit）已修复（方案 A）：前两条 RUN 显式 `KOALA_CO_CSTACK=1M`，ASan/debug/release 全过

---

### 详细描述

<details>
<summary><b>📌 现象</b></summary>

- `./test-asan.sh`：lit 唯一失败 `test-run/test_task_cstack_default.kl`（第二条
  RUN，`KOALA_JIT=0`）；ctest `c_fiber` 失败（`AddressSanitizer: stack-overflow`）。
- 同一源码的 debug / release 构建全部通过。
- 2026-12-09 在正确 ASan 库环境下连跑 5 次，lit 失败 5/5 稳定复现；
  `git archive HEAD` 全新 DebugASAN 构建同样失败（HEAD 即 `10079993` 本身）。

</details>

<details>
<summary><b>🔬 最小复现</b></summary>

```bash
# lit：depth(200) 本应放进默认 512K 任务栈（期望 print false），ASan 解释器下溢出
env KOALA_THREADS=1 KOALA_JIT=0 build/asan/bin/koala test/test-run/test_task_cstack_default.kl
# 输出 "Failure in func 'depth'" 而非期望的 false；JIT 的第一条 RUN 通过（JIT 帧小）

# ctest（修复前）：C 递归 recurse(1500)（每帧 pad[32]）在 fiber 栈上溢出
build/asan/bin/test_fiber
# ==...==ERROR: AddressSanitizer: stack-overflow ... test_fiber.c:128 in recurse
# 同一二进制设 KOALA_CO_CSTACK=2M 后 15/15 全过（定位到栈容量，非内存损坏）
```

</details>

<details>
<summary><b>🧩 根因（2026-12-09 更正）</b></summary>

- **引入点是 `10079993`（2026-12-08 21:04 提交）本身**：task 默认 C 栈 8M → 512K，
  提交前只跑了 debug/release，未跑 `./test-asan.sh`。
  早先记录的「纯净 HEAD 既有问题」结论有误——对照用的 HEAD 就是嫌疑 commit，
  只能排除本轮未提交改动，不能排除该 commit。
- ASan 红区 + 多保存寄存器放大栈帧（objdump 实测）：
  - `recurse`：debug 304B/帧 → ASan 448B/帧；1500 层需 ~656K，
    512K 可用 523,264B（扣共享页 1K）只够 ~1168 层。
  - 解释器每层 Koala 调用对应多层 C 帧：ASan 下实测 `depth(180)` 过、
    `depth(200)` 溢出（~2.6–2.9K/层），用例阈值 200 按非 ASan 帧标定。
- `recurse(1500)` 用例来自 `a6935b6a`，当时 8M 栈下 ASan 也能过；
  `test_task_cstack_default.kl` 是 `10079993` 新增、只在非 ASan 下验证过。

</details>

---

### 修复方案

<details>
<summary><b>✅ c_fiber：拆出独立测试（2026-12-09 已落地）</b></summary>

- [x] 新建 `test/test-c/test_fiber_deep.c`：搬入 `recurse`/`deep_fn`/
  `test_deep_recursion`，`main()` 在首次 `kl_co_config` 前
  `setenv("KOALA_CO_CSTACK", "2M")`（配置每进程只读一次 env 并缓存，
  故必须独立进程）；测试名同步改为 "2M task fiber stack"。
- [x] `test_fiber.c` 删除深递归段，保持 512K 默认栈验证（15/15）；
  `CMakeLists.txt` 注册 `c_fiber_deep`（ctest 13 → 14）。
- [x] ASan 验证：`c_fiber` 15/15、`c_fiber_deep` 1/1。

</details>

<details>
<summary><b>✅ test_task_cstack_default.kl：方案 A（2026-12-09 已落地）</b></summary>

- [x] 前两条 RUN 行显式加 `KOALA_CO_CSTACK=1M`（用户选定方案 A，栈值取能过的
  最小整值）：ASan 解释器下 `depth(340)` 仍可容纳，对 200 的余量 ≥1.7×；
  64K 的 SMALL 行保持不变，继续验证显式小栈溢出。
- [x] 头注释同步：说明 1M 是为 ASan 帧放大预留（默认 512K 在 ~180 层溢出）。
- [x] 验证：ASan / debug / release 三构建 lit 单测全过；ASan 全量 lit 693/693。
- 未采纳：方案 b（拆分新用例）、方案 c（降阈值到 100，削弱默认栈容量验证）。

</details>
