# 178. seq 字面量 `for` 单步幻影回退：融合比较分支（`jmp_int_lt`）丢 loc

→ [返回索引](issues.summary.md)

- [ ] 融合比较分支（`jmp_cond` / `fused_jmp` / `ref_fused_jmp`）在 cgen 补 loc
- [ ] seq 字面量 `for` 单步停点单调（不再回退到退出行）
- [ ] 回归测试与三套验证

### 详细描述

---

<details>
<summary>🔍 现象（range/iterator 修复验证中发现）</summary>

`for i in [1,2,3] { sum += i }`（seq 字面量）在 kldb 里 `n` 单步，停点序列为
`3→6→4→3→6→4→3→6→4…`（3=`for` 行、4=循环体、6=循环后 `print`）。退出行 6
本应只在循环结束出现一次，却每轮都出现——幻影回退。

同族的 range（`for i in range(10)`）与 iterator（`for (k,v) in d.items()`）
两种 `for` 本轮已修复（见「已实施的相关修复」），单步停点单调；唯独 seq
字面量仍幻影。

</details>

<details>
<summary>🧭 根因初步分析</summary>

seq 字面量 `[1,2,3]` 被优化成「`len` + 索引」循环，条件 `cmp(index, len)` 被
isel 融合为 `jmp_int_lt`（fused jmp）。cgen linearize 的分支路径
（`src/parser/backend/cgen.c:1428-1436`）对 `OP_IR_JMP_COND` / `fused_jmp` /
`ref_fused_jmp` 只 `build_mach_insn`，**不调用 `fill_mach_insn`**，故不附 loc；
`lower_fused_jmp`（`cgen.c:1533`）原地更新 `mi` 也不补 loc（`mi->loc` 保持
NULL）。回边 pc 经 `find_lineinfo`（最大 lineinfo pc ≤ 当前 pc）解析到退出行。

本轮 irgen 的 `set_loop_ctrl_loc` 已给 loop-cond 块的 IR `cmp`/`jmp_cond` 补了
`for` 行 loc，但融合分支在 cgen 把 loc 丢掉，故对 seq 无效。range 之所以已修，
是因其条件经 `select`（步长方向）未被融合，`int.lt_imm` 走一般路径保留了 loc。

与 issue-172 / issue-174（语句缺 loc）同属 lineinfo 缺失族，但本条是**后端融合
分支丢 loc**，路径不同。

</details>

<details>
<summary>📋 最小复现</summary>

```sh
printf 'func main() {\n    var sum = 0\n    for i in [1,2,3] {\n        sum += i\n    }\n    print(sum)\n}\n' > /tmp/test_seq.kl
source env.sh
printf 'n\nn\nn\nn\nn\nn\nn\nn\nq\n' | koala /tmp/test_seq.kl ++ --debug
# 停点 3→6→4→3→6→4…（6 为退出行，幻影）
```

字节码佐证：`koala /tmp/test_seq.kl ++ --dump=code`，loop-cond 为
`jmp_int_lt r3, r2, 7`（融合分支，无 lineinfo 条目）。

</details>

<details>
<summary>🌐 影响范围</summary>

不止 seq `for`：**所有**被融合的条件分支（`if` / `while` / `for` 的
`jmp_int_*` / `jmp_ref_*`）都丢 cond loc。凡回边或断点落在融合分支 pc 上，
`find_lineinfo` 都会回退到邻近行。修复影响面广，需全量回归核对 traceback 期望。

</details>

### 修复方案

---

<details>
<summary>🛠️ 建议修复策略（待讨论，未实施）</summary>

在 cgen linearize 分支路径（`cgen.c:1428-1436`）为分支指令补 loc：从
`fill_mach_insn` 抽出 loc-only 辅助函数（避免其对操作数的填充与
`lower_branches` 冲突），对 `jmp_cond` / `fused_jmp` / `ref_fused_jmp` 调用。
融合分支的 loc 应取原 `cmp` 的 loc（isel 融合时需把 cmp 的 loc 传给融合 insn，
或 irgen 已给 `jmp_cond` 补的 loc）。

注意：影响所有融合条件分支，修后需 debug/release/asan 三套全量回归，核对既有
traceback / 断点期望是否漂移。用户决定本轮仅记录、暂不实施。

</details>

<details>
<summary>✅ 已实施的相关修复（本轮，range/iterator）</summary>

- `src/parser/irgen.c`：新增 `set_loop_ctrl_loc`，给 loop-cond / loop-cond-incr
  块补 `for` 语句行 loc（`emit_ir_for_stmt` 两处调用）。
- `src/parser/backend/cgen.c`：`fill_mach_insn` 里 `loc->pc = -1` 哨兵，标记
  「pc 未回填」；被合并消除的 move 会留下孤儿 loc。
- `src/parser/write_klc.c`：写行表 / 内联表时丢弃 `pc < 0` 的孤儿 loc，避免其
  破坏行表 pc 有序性使 `find_lineinfo` 二分失效。

range 与 iterator 两种 `for` 的幻影回退已消除。seq 字面量因融合分支丢 loc 仍
幻影，即本条待修项。另见 issue-21（koala 经 PATH 委托安装版 koalac，需
`./install-debug.sh` 后修复才生效）。

</details>

<details>
<summary>🧪 验证（range/iterator）</summary>

- range：`23→24→26→27→28→26→27→28…`，不再回退到 24。
- iterator（`d.items()`）：`2→4→5→4→5→4→5→4→7`，单调无幻影。
- 全量回归绿：lit 718/718、C 16/16（`./test-debug.sh`）。

</details>