# 168. debug 剖面标量 `let` 全被 copy-prop 转发消除：`p <局部>` 只能报「已优化消除」

← [返回问题索引](../issues.summary.md)

- [x] 方案 A 已实施（2026-12-19，用户批准）：debug 剖面保留命名局部——
  const-copy-prop 不转发 let 使用 + isel 不把单使用命名局部钉进调用槽
- [x] test_debug_print.kl 定稿转绿：`p y`/`p w`/`p a`/`p o` 显示实值，
  未赋值 `w` 为 nil，真正无使用的 `unused` 仍报「已优化消除」
- [x] 全量回归通过：lit 709/709 + C 16/16，正常剖面字节码不变（无警告）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

调试器步骤 6（`p <名字>`）实现后发现：`--debug` 剖面下，绝大多数
命名局部不在名表中，`p y` 报 `no local or global named 'y'
(optimized away?)`。调试器侧行为符合设计文档 §5.2（被 opt 消除的
局部明确提示、不显示错值），但**消除面远超设计预期**：设计举例是
`let y = x` 这类纯拷贝，实际是**所有可传播类型的单赋值 `let`**
（int/float/bool/str/range/tuple/optional）全部被消除——最常见的
标量局部恰恰是调试时最想看的值，`p` 的实用价值大打折扣。

</details>

<details>
<summary>🧪 最小复现</summary>

```
func helper(x int) int {
    let y = x + 1
    let w = y + 1
    return w
}

func main() {
    print(helper(3))
}
```

```
$ printf 's\ns\np y\np w\nc\n' | koala --debug t.kl
> t.kl(8)main()
    print(helper(3))
(kldb) > t.kl(2)helper()
    let y = x + 1
(kldb) > t.kl(3)helper()
    let w = y + 1
(kldb) no local or global named 'y' (optimized away?)
(kldb) no local or global named 'w' (optimized away?)
(kldb) 5
```

期望（设计意图）：`p y` → 4、`p w` → nil（尚未赋值）。
`p x` → 3 正常（参数幸存）。

</details>

<details>
<summary>🧬 根因</summary>

`const_copy_prop.c:1209-1220`：dst 为 `let`（KLR_INSN_FLAGS_CONST）
且源类型可传播（`type_allowed_to_prop`，:15-30：INT/FLOAT/BFLOAT16/
BOOL/STR/range/tuple/optional）时，`replace_uses_except_nil_unwrap`
**全函数替换该局部的所有使用**为源值（`ret %w` → `ret %1`、
`y + 1` → `%0 + 1`）。局部失去全部使用后，DCE 把 `OP_IR_LOCAL`
声明与 `move` 一并删除（IR dump 实证：Iter 1 DCE 后 helper 只剩
两条 add + ret）。

名表来源是幸存的 `OP_IR_LOCAL`（write_klc.c:479 `write_local_names`），
声明被删 → 名表无条目。`--simple-ra` 只保证「幸存局部槽位稳定」，
管不到「局部是否幸存」。

</details>

<details>
<summary>📏 边界（实证幸存清单）</summary>

- **参数**：幸存（`p x` 正确）。
- **全局**：幸存（模块根，`p g` 正确）。
- **重赋值 `var`**：幸存（第二次赋值杀死拷贝记录，`ret %y` 保留）。
- **类类型 `let` 且被使用**：幸存（class 不可传播，`p o` 正确，
  含 koala `to_str` 重入求值路径）。
- **标量单赋值 `let`**：全灭（int/str 等，即使被使用——使用被转发）。
- **未使用的任何局部**：DCE 删除（合理）。

</details>

---

### 修复方案

<details>
<summary>✅ 方案 A 已实施（2026-12-19，用户批准）</summary>

debug 剖面（`--simple-ra`）保留命名局部，正常剖面字节码逐条不变。共两处改动：

1. **const-copy-prop 不转发 `let` 使用**（`const_copy_prop.c:1210`）：
   `try_const_copy_prop` 对 `dst->flags & KLR_INSN_FLAGS_CONST` 在
   `simple_ra_enabled()` 时跳过 use→src 重写，局部保住使用、不被 DCE 删除。
   `var` 拷贝不受影响（记录已被重赋值杀死）。
2. **isel 不把单使用命名局部钉进调用槽**（`isel.c:477 allow_fixedslot`）：
   第二根因——`lower_call_argument` 对 `use_count==1` 的实参直接把定义指令
   钉为 `fixedslot=1`（调用区），命名局部随之失去独占寄存器、被
   `write_local_names` 跳过（`p a`/`p o` 报「已优化消除」，且槽位会被后续
   调用覆盖）。debug 剖面对**有名字的 local** 返回 0，改走匿名拷贝分支，
   命名局部保住独占寄存器；匿名临时值仍可钉槽（不影响调试）。

验证：`p y`→4、`p w`→7、`p a`→5、`p o`→Box(5)、`p r0`→3、`p g`→100、
未赋值 `w`→nil、`unused`→「已优化消除」；test_debug_print.kl / test_debug_step.kl
转绿；全量 lit 709/709 + C 16/16，正常剖面无警告（字节码不变）。

</details>

<details>
<summary>🛠️ 方案 A（推荐，待批准：改编译器）</summary>

debug 剖面（`enable_simple_ra`）下跳过 const_copy_prop 对 `let`
的全局使用转发（:1209-1220 分支），保留 `move %y, %0` 与对 `%y`
的使用；LVN/DCE/常量折叠等其余优化照旧。命名局部由此保住独占槽位，
`p y` 按设计工作（-O2 -g 中「named locals preserved」的常见做法）。

- 改动点：const_copy_prop pass 读取编译选项（pass 的 void *data
  已携带上下文，需确认透传路径），仅 debug 剖面生效。
- 正常剖面字节码**完全不变**；debug 剖面局部槽位变多（256 上限
  压力略增，设计 §9.2 已声明）。
- 需全量回归 + test_debug_print.kl（已按此期望编写）转绿。
- 与 issue 167（RET 无 lineinfo）同属 debug 体验缺口，可一并修。

</details>

<details>
<summary>🛠️ 方案 B（不改编译器，适应现状）</summary>

接受现状语义：`p` 对参数/全局/重赋值 var/对象局部有效，标量 let
报「已优化消除」。重写 test_debug_print.kl 只用幸存种类，并在
docs/koala_debug.md §5 把「消除面」如实写清（所有可传播类型的
单赋值 let，而非仅纯拷贝）。零编译器风险，但 `p` 的实用性有限，
与设计动机（simple RA + 名表 = 按名看局部）相悖。

</details>