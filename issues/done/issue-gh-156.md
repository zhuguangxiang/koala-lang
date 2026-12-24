# gh-156. SCCP 删除不可达块遗漏跳转目标块 use：continue 死循环触发 heap-use-after-free

← 返回 [问题索引](../issues.summary.md)

- [x] 根因定位：`remove_unreachable_blocks` Phase 2 只清理 insn 操作数，跳过跳转目标块操作数（gdb 现场证实）
- [x] 修复 `src/parser/opt/sccp.c`：Phase 2 把指向不可达块的块操作数纳入 pass 0 清理
- [x] 防回归断言 `src/parser/klr/ir.c`：`klr_erase_block` 释放前断言 `use_list` 为空且 `use_count == 0`
- [x] 验证（2026-12-24）：`./test-asan.sh` 全量回归，原失败的 test-ir/test_sccp.kl、test-run/test_sccp.kl 均 PASS，lit 738 过 + 1 unsupported，C 15/15
- [x] 验证（2026-12-24）：`./test-debug.sh` 全量回归，lit 738 过 + 1 unsupported，C 16/16，新断言无误伤

---

### 详细描述

<details>
<summary>🐞 现象</summary>

`./test-asan.sh` 下两个用例失败，其余构建（debug/release）通过：

- `Koala-Test :: test-ir/test_sccp.kl`
- `Koala-Test :: test-run/test_sccp.kl`（连带效应：koalac 编译崩溃 → 输出为空 → filecheck 报 `'<stdin>' is empty`）

两者是同一个 ASan 报告：`heap-use-after-free`，WRITE of size 8 in `__list_remove`（list.h:71）。

- 崩溃栈：`remove_unreachable_blocks`（sccp.c:756）→ `klr_erase_block` → `klr_erase_insn` → `fini_use` → `list_remove`，写入已 free 的块内存。
- 释放方：同一 pass 中先被 `klr_erase_block` + `mm_free` 的另一个不可达块（`new_block` 分配，`emit_ir_while_stmt` 创建）。
- gdb 现场：崩溃函数 `test_dead_loop_let`，正在删除不可达 `while-body` 块，其终结指令 `OP_IR_JMP_COND`（`if y == 8 { continue }` 合并后的分支）的操作数引用**先被释放的 `while-cond` 块**（`ref kind = KLR_VALUE_BLOCK`，`use_link.prev/next` 仍指向已释放块的 `use_list` 头）。

</details>

<details>
<summary>🔬 最小复现</summary>

```koala
func dead_loop_let(c bool) int {
    var y = 1
    if false {
        y = 5
        while y < 100 {
            let d = y * 2
            y = d
            if y == 8 { continue }
        }
    }
    return y
}
func main() { print(dead_loop_let(true)) }
```

`build/asan/bin/koalac min.kl --ssa --dump=ssa` 必现。去掉 `continue` 的同构死循环（`test_dead_loop`）不崩。

</details>

<details>
<summary>🧩 根因</summary>

`sccp.c` `remove_unreachable_blocks` Phase 2 预清理不可达块之间的引用时，过滤条件 `!klr_is_insn(val)` 把**块操作数**跳过：

- `klr_build_jmp` / `klr_build_jmp_cond` 把目标块作为普通 use 操作数挂进块的 `use_list`；
- Phase 3 按链表顺序逐块 `klr_erase_block` + `mm_free`，`while-cond` 在 `while-body` 之前被释放；
- `while-body` 的分支指令仍持有对 `while-cond` 的 use，删除时 `fini_use` 写已释放内存 → UAF。

为什么只有带 `continue` 的死循环崩：irgen 里循环体末尾不是 `jmp header`，而是重新求值条件 `br %cond, body, end`（irgen.c:3441），只有自引用和前向引用，删除顺序安全；`continue` 产生**后向引用 `while-cond`** 的跳转，正好踩中删除顺序。

为什么只有 ASan 失败：写已释放内存是 UB，debug/release 下该内存通常尚未复用，`list_remove` 静默"成功"；ASan 的 poison/quarantine 使其必现。

对照：`cfg_bb_opt.c` 的 `klr_remove_unused_block`（94–103 行）删除前把不可达块中所有非 def 操作数（含块操作数）统一清空，做法正确；SCCP 这份实现漏掉了块操作数。

</details>

<details>
<summary>💥 影响</summary>

- 所有含 `continue`（或类似后向跳转）的死循环经 SCCP 优化即触发 UAF；非 ASan 构建为静默 UB，结果碰巧正确，存在被堆复用放大成错编译/崩溃的风险。
- `klr_erase_block` 原先不检查残留 use，debug 构建无法拦截此类 bug（`klr_erase_insn` 已有同类断言）。

</details>

---

### 修复方案

<details>
<summary>✅ 已实施</summary>

- `src/parser/opt/sccp.c` `remove_unreachable_blocks` Phase 2：过滤条件改为按操作数类别判断死引用——insn 操作数看 `((KlrInsn *)val)->bb->visited`，块操作数看 `((KlrBasicBlock *)val)->visited`；块操作数均为非 def use，在 pass 0 统一 `clear_operand_at`，先于任何块被释放。
- `src/parser/klr/ir.c` `klr_erase_block`：`mm_free` 前新增 `ASSERT(list_empty(&bb->use_list))` 与 `ASSERT(bb->use_count == 0)`，与 `klr_erase_insn` 的既有断言对齐，让 debug/ASan 构建都能拦截此类 bug（release 下 NDEBUG 关闭）。
- 其余 `klr_erase_block` 调用路径已核对：`klr_remove_only_jump_block` 仅在 `use_count == 0` 时删除；`klr_remove_unused_block` 先清所有非 def 操作数；`klr_merge_block` 不直接释放块。

</details>

<details>
<summary>🧪 验证</summary>

- 回归用例：现有 `test/test-ir/test_sccp.kl`、`test/test-run/test_sccp.kl` 的 `test_dead_loop_let` 在 ASan 下即为有效回归，无需新增 .kl 文件。
- 最小复现（/tmp/min_dead_loop_let.kl）修复后 `koalac --ssa --dump=ssa` exit=0，无 ASan 报告。
- `./test-asan.sh`（2026-12-24）：lit 740 发现，738 过 + 1 unsupported + 1 失败（test-ir/test_escape.kl，在研 escape 分析的既有失败，与本修复无关，用户确认不管）；C 15/15；两个 sccp 用例 PASS。
- `./test-debug.sh`（2026-12-24）：lit 738 过 + 1 unsupported + 同一 escape 既有失败；C 16/16；新断言未在任何其他路径触发。

</details>

<details>
<summary>🔗 关联</summary>

- GitHub: zhuguangxiang/koala-lang#156。

</details>
