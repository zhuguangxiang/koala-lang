# 167. `return <局部>` 行无 lineinfo：调试器无法在 return 行下断点/单步

← [返回问题索引](../issues.summary.md)

- [x] 为 OP_RET / OP_RET_VOID 附带语句 loc（2026-12-19 完成，用户批准）
- [x] 新增回归用例（test_debug_step.kl 的 STEP/RET/FINISH 覆盖 return 行停点；lit 709/709 + C 16/16）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`--debug` 剖面下，`return y`（纯局部值返回）编译出的 OP_RET 不带
lineinfo：`b <return行>` 报 "no line N"，单步 `s` 直接跳过该行
（从上一行进入调用者的下一行）。`return x + 1` 不受影响——
lineinfo 由表达式的 ADD 指令携带。

根因：`emit_ir_return` / `build_return`（src/parser/irgen.c:3221 / 2961）
对 `klr_build_ret` 生成的指令从不调用 `klr_set_loc`，而
`klr_append_insn`（src/parser/klr/insn.c:121）不自动附带 loc；
`klr_build_ret_void`（无值 return）同样受影响。lineinfo 表由
`m->locs` 生成（src/parser/write_klc.c:584），RET 无 loc → 该行无条目。

发现于调试器步骤 5（单步）测试：test_debug_step.kl 的 helper
`return y` 行无法停住。调试器侧行为正确（只在 lineinfo 行事件停），
属编译器 lineinfo 缺失。

</details>

<details>
<summary>🧪 最小复现</summary>

```
func helper(x int) int {
    let y = x + 1
    return y
}

func main() {
    let a = helper(3)
    print(a)
}
```

```
$ printf 'b 3\nc\n' | koala --debug t.kl
> t.kl(7)main()
    let a = helper(3)
(kldb) no line 3 in 't.kl'
```

期望：`breakpoint 1 at t.kl:3 in helper()`，`c` 后停在第 3 行。

</details>

---

### 修复方案

<details>
<summary>🛠️ 建议方案（待讨论）</summary>

在 `emit_ir_return` 为 ret 指令附带语句 loc：让 `build_return`
接受 loc 参数（或 `klr_build_ret` 返回 KlrInsn* 以便调用方
`klr_set_loc`），ret_void、with-scope、普通三条路径一并覆盖。
修复后新增 --debug test-run 用例：`b <return行>` 命中、`s` 能
停到 return 行。注意：会增加所有剖面的 lineinfo 密度（traceback
也更精确），需全量回归。

</details>

<details>
<summary>✅ 已实施（2026-12-19）</summary>

- `klr_build_ret` / `klr_build_ret_void` 改返回 `KlrValue *`
  （ir.h:941/944、klr/insn.c:460/471），调用方得以 `klr_set_loc`。
- `build_return` 增 `Loc` 参数并在 ret 指令上 `klr_set_loc`；
  `emit_ir_return` 三条路径（普通 / with-scope / ret_void）传 `stmt->loc`；
  lambda 体传 `lambda->body->loc`；表达式体函数（`func f() = expr`）传 `exp->loc`。
- `klr_add_last_return`（`__init__` 合成尾 ret）无源 loc，保持不带 loc。
- 全剖面生效（非 debug 专属）：traceback 与内联克隆的 return 行更精确；
  内联克隆原以 `call->loc` 兜底（inline.c:603），RET 自带 loc 后保留自身行。
- 回归：test_debug_step.kl 的 STEP（`s` 停 return 行 18）、RET（`n` 停 18）
  已按新行为定稿；全量 lit 709/709 + C 16/16，无警告。return 行现已是停点。

</details>