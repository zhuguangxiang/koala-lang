# 172. `let x = <全局>` 语句无 lineinfo：调试器首停/断点跳过该行

→ [返回索引](issues.summary.md)

- [x] 复现确认：名表完好（`x -> r1`，`p x` 显示实值），仅该行无 lineinfo；`b <行>` 报 no line，首停跳到下一行
- [ ] 定位 irgen/isel 丢失语句 loc 的具体路径（等待用户指令）
- [ ] 修复（等待用户指令）
- [ ] 新增 lit 回归用例（等待用户指令）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

debug 剖面下，`let x = <全局变量>` 语句没有任何 lineinfo 条目：

- 调试器首停跳过该行，直接停在下一条语句；
- `b <该行>` 报 `no line <n> in '<file>'`，无法在该行下断点/单步。

与 issue-167（`return <局部>` 行无 lineinfo）同类，但来源是全局加载路径。
**名表不受影响**：`--dump=locals` 显示 `x -> r1`，停点后 `p x` 正确显示 10，
说明 OP_IR_LOCAL 与赋值都在，仅语句 loc 缺失。

发现于 issue-171 评审修复的回归测试编写过程（test_debug_long_line 最初
以 `let x = g` 作首语句，首停落在下一行导致 CHECK 失败；该测试已改用
函数调用作首语句，与本问题解耦）。

</details>

<details>
<summary>🔍 最小复现</summary>

```
var g int = 10

func main() {
    let x = g
    let y = x + 1
    print(y)
}
```

```
$ printf 'b 4\nl\nc\n' | koala --debug t.kl
> t.kl(5)main()          # 应停在第 4 行 let x = g
    let y = x + 1
(kldb) no line 4 in 't.kl'
```

对照：`koala -c --debug --dump=locals t.kl` 输出 `x -> r1`、`y -> r3`，
名表完好；`p x` 在停点显示 10。

</details>

---

### 修复方案

<details>
<summary>🛠 建议（待用户确认）</summary>

初步分析：irgen 为 `let x = <全局>` 生成的 global_get/move 指令链上，
携带语句 loc 的指令被消除或从未附上 loc（参照 issue-167 的修法：
在 build 路径上把语句 loc 附到真正发射的指令上）。

建议新增测试：`test_debug_global_let.kl`——首语句 `let x = <全局>`，
CHECK 首停落在该行、`b <行>` 可下断点、`p x` 显示实值。

等待用户明确指令后再定位与修复。

</details>
