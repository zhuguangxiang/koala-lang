# 11. 原生代码连续分配多个对象时，C 局部变量不是 GC root

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-31）—— 临时 root 机制（shadow stack `kl_gc_protect`）已落地；本次补齐 `os_pipe` / `os_run` 两处遗漏
- [x] 回归：新增 `test/test-ut/test_gc_os_stress.kl`（`KOALA_GC_PERCENT=0 KOALA_GC_MAX=1M`，stw + cms 双 RUN），30000 次 pipe 读写往返 + 3000 次 `os.run("cat")` 流往返
- [x] 验证（2026-12-31）：去掉保护后压力用例在第 1 次 GC 即崩（`raw_writer_write_str` 类型断言，os.c:455）；恢复保护后 stw/cms 均通过；gc/os 相关 lit 40/40 通过

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`os.run()`、`os.pipe()` 等原生函数先创建 Raw 对象并存放在 **C 局部变量**中，再创建 Process/tuple 把它们挂上去。若中间某次分配达到阈值触发 GC，**尚未挂上的对象会被误回收**。

原生代码中途回调用户代码（`__hash__`、`__eq__`、`next()` 等）时，C 局部变量持有的新对象同样不受保护（如 dict `|` 的结果、hashset `is_subset` 的临时表中的元素）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 实际修法（2026-12-31）</b></summary>

临时 root 机制已由 `include/runtime/shadowstack.h` 提供：`kl_gc_protect(&obj, ...)` 把 C 局部变量的地址压入 `ks->shadow` 链，`__attribute__((cleanup))` 在作用域退出时自动 pop；GC 标记扫描 shadow 链（`gc_cms.c` 的 `gc_mark_stack` / `gc_stack_shade_roots`）。dict `|`、hashset `is_subset` 等回调场景早已接入。

本次补齐 `src/modules/os.c` 的两处遗漏：

- `os_pipe`：两个 Raw 对象改为先建 `r`、`kl_gc_protect(&r, &w)` 后再建 `w`，最后组 tuple；
- `os_run`：`_stdin/_stdout/_stderr` 先置 NULL 并 `kl_gc_protect` 三者，再依次创建，最后传给 `kl_new_process`。

</details>
