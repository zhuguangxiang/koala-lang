# gh-187. SSA unroll fix_exits 未判空 JMP_COND 保留槽致 segfault（-O --unroll）

← 返回 [问题列表](../issues.summary.md)

- [x] 修复：`is_loop_val`（unroll_ssa.c）先判操作数非空，NULL 保留槽不再解引用
- [x] 回归：新增 lit 用例 test_unroll_ssa_exit_branch.kl（循环后紧跟 if 的出口块形态），lit 750 总 / 746 过 / 4 不支持 / 0 失败，C 测试 18/18
- [x] 全量回归：./test-debug.sh（lit 750 总 / 746 过 / 4 不支持 / 0 失败，C 测试 18/18）+ ./install-debug.sh && ./build-std-koala-examples.sh（24 个测试汇总全 0 failed，JIT + no-JIT + `-O` 阶段全过，`-O --unroll --rsi` 的 tarfile.klc 正常生成）双绿

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/187

### 详细描述

---

<details>
<summary>📋 现象</summary>

`koala -c -O --unroll`（转发 koalac `--ssa --unroll`）编译 libs/koala/tarfile 时
内嵌 koalac 段错误（signal 11）。libs/std、libs/koala 两个 ws 的 `options` 加入
`--unroll --rsi` 后，由 build-std-koala-examples.sh 的 `-O` 全量阶段暴露
（默认管线全绿；`-O --rsi` 不崩，因 SSA 管线跳过 rsi）。

崩溃栈：`kl_unroll_ssa → peel → fix_exits（unroll_ssa.c:561）→ is_loop_val →
klr_is_insn(NULL)`，出错函数 tarfile `header_block`（校验和循环
`while i < CHKSUM_LEN`，CHKSUM_LEN=8 对应 K=8）。

</details>

---

<details>
<summary>🔍 根因</summary>

`klr_build_jmp_cond`（insn.c:410-415）创建 4 操作数布局
`[cond, NULL, then_bb, else_bb]`，槽 1 为融合跳转保留、**恒为 NULL**
（注释 `reserved for jmp_cond_fused`）。其他 pass 均绕开：normalize.c:88、
ssa.c:316 跳过，传统 unroll.c:339-340 只读槽 2/3，verify.c:174 只查 2..3，
inline.c:350 显式判空。

唯独 `unroll_ssa.c` 的 `fix_exits`（:557-567）盲扫出口块所有非 phi 指令的全部
操作数，未判空即调 `is_loop_val` → `klr_is_insn` 解引用 NULL。同文件 peel 的
D 步骤（:676/:679）已判空，`fix_exits` 漏检；`is_loop_val` 全库仅此一个调用点。

触发条件（两条同时满足）：

1. SSA 管线 `--unroll` 识别并 peel 一个常量计数循环；
2. 某个出口块（有来自循环内的入边）以 `jmp_cond` 结尾——典型形态是循环后紧跟
   `if`，分支落在 irgen 生成的 `while-end` 块里。分支条件是否用到循环值无关。

现有 lit 用例 test_unroll_ssa.kl 的出口块都以 ret/jmp 结尾，未覆盖此形态。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
func f(x int) int {
    var i = 0
    while i < 8 { print(i); i = i + 1 }
    if x > 0 { return 1 }
    return -1
}
```

`koalac --ssa --unroll --write-klc min.kl -o x.klc` → RC=139（修复前）。

注意：若循环值逃逸到出口块的后继块（如 `return s` 在 if-then 里直接用累加器），
`recognize` 的 live-out 检查（:341-344）会拒绝展开，反而不崩——复现需计数器
不逃逸（或经出口 phi 合法逃逸）。

</details>

### 修复方案

---

<details>
<summary>✅ 修复记录（2026-12-30）</summary>

`is_loop_val`（unroll_ssa.c:120）入口先判 `val` 非空再调 `klr_is_insn`：
NULL 不是循环值，语义自洽，且覆盖未来其他带 NULL 操作数的指令形态。
`insert_exit_phi:530` 用 `== v` 比较，NULL 无害，无需改动。

</details>

---

<details>
<summary>🧪 回归验证</summary>

- lit 回归 test/test-ir/test_unroll_ssa_exit_branch.kl：最小复现形态，
  `--dump=ssa` + filecheck 断言展开为 8 次常量 print、无 phi 残留、
  出口条件分支保留。
- 2026-12-30 验收：./test-debug.sh lit 750 总 / 746 过 / 4 不支持 / 0 失败，
  C 测试 18/18；./install-debug.sh && ./build-std-koala-examples.sh 全绿
  （24 个 wombat test 汇总全 0 failed；koala --force 重建 + `koala test -O`
  阶段通过，`-O --unroll --rsi` 的 tarfile.klc 正常生成）。

</details>
