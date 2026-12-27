# gh-171. 单赋值 var 的函数值：-O2 去虚化并折 unwrap，-O1 保留间接调用（immutable 门槛）

← 返回 [问题列表](../issues.summary.md)

- [x] 定方向 A（2026-12-27 用户裁定）：**认可差异、SSA 更强、不修**——O1 保持 immutable 门槛，O2 单定义去虚化保留；本单作为已知差异归档（同 gh-168 处理）
- [x] 说明：安全性已核实——koala 闭包不捕获 local（`test_lambda_error.kl` 编译期拒绝）、无取地址/按引用，local var 无法经别名改写，「单定义」判据可靠；多赋值按到达定义解析（p9：`g=twice; g=thrice; g(3)` 两侧均 9，O2 直调 @thrice）
- [x] 回归：`test_ssa_func_unwrap.kl` var_unwrap CHECK 继续锁定分歧（不改）；`test_func_unwrap_o2.kl` 三 RUN 语义一致；逃逸边界已核实，无需新增用例

### 详细描述

---

<details>
<summary>📋 现象</summary>

**单赋值 `var` 持有函数值**时，`-O2` 把间接调用去虚化成直接调用、并把 `f!` 的 unwrap cast 折掉；
`-O1` 两者都保留。`let` 与 int 类型的 `var` 无此差异。

不是正确性问题：两条路径运行结果一致（`test/test-run/test_func_unwrap_o2.kl` 三 RUN 全过），
只是优化强度不同。gh-166 要求「严格对齐 const_copy_prop」，故单独登记跟踪。

| 用例 | -O1 终态 | -O2 终态 |
|---|---|---|
| `var a IntFn? = twice; a!(3)` | local + move + `cast %a` + 间接 call | `call @twice [const], 3` |
| `var f IntFn = twice; f(3)` | `move %f, @twice` + `call %f` | `call @twice [const], 3` |
| `let f IntFn = twice; f(3)` | `call @twice [const], 3` | 同上（一致） |
| `var a = 5; a + 1` | `ret 6` | `ret 6`（一致） |

</details>

---

<details>
<summary>🔁 最小复现与测试用例</summary>

```koala
type IntFn = func(int) int

func twice(v int) int { return v * 2 }

// 可选函数 + 强制 unwrap：-O1 保留 cast，-O2 折掉
func var_unwrap() int {
    var a IntFn? = twice
    return a!(3)
}

// 非可选也一样：-O1 间接调用，-O2 直接调用
func var_fn() int {
    var f IntFn = twice
    return f(3)
}

// 对照 1：let 两条路径都直接调用
func let_fn() int {
    let f IntFn = twice
    return f(3)
}

// 对照 2：int 的 var 两条路径都折叠
func var_int() int {
    var a = 5
    return a + 1
}
```

`var_unwrap` 已固化在 `test/test-ir/test_ssa_func_unwrap.kl`（双 RUN 对拍），当前 CHECK 就是**锁定分歧**：

```
// OPT-LABEL: --- IR Dump After dead-code-elimination (Iter {{[0-9]+}}) [@var_unwrap] ---
// OPT: %0 = cast %a (func(int64)int64)? to func(int64)int64
// OPT-NEXT: %1 = call %0 func(int64)int64, 3 int64

// SSA-LABEL: --- IR Dump After de-ssa [@var_unwrap] ---
// SSA-NOT: cast
// SSA: %0 = call @twice [const], 3 int64
// SSA-NEXT: ret %0 int64
```

运行侧 `test/test-run/test_func_unwrap_o2.kl` 的 `var_unwrap()` 在默认 / `-O2` / `KOALA_JIT=0`
三 RUN 下都输出 `6`。

</details>

---

<details>
<summary>🧾 IR 对照（实测全块）</summary>

`-O1`（`koalac x.kl --opt --dump=ir`，终态）：

```
--- IR Dump After dead-code-elimination (Iter 1) [@var_unwrap] ---
  func @var_unwrap() int64 {
  %bb0(entry):
        %a = local (func(int64)int64)?
        move %a (func(int64)int64)?, @twice func(int64)int64
        %0 = cast %a (func(int64)int64)? to func(int64)int64
        %1 = call %0 func(int64)int64, 3 int64
        ret %1 int64
  }
```

`-O2` de-ssa 之前（`--ssa --dump=ssa`，licm 阶段）：SSA 重命名已把函数符号喂进 cast

```
--- IR Dump After licm [@var_unwrap] ---
  func @var_unwrap() int64 {
  %bb0(entry):
        %0 = cast @twice func(int64)int64 to func(int64)int64
        %1 = call %0 func(int64)int64, 3 int64
        ret %1 int64
  }
```

`-O2` 终态（de-ssa 清理后）：

```
--- IR Dump After de-ssa [@var_unwrap] ---
  func @var_unwrap() int64 {
  %bb0(entry):
        %0 = call @twice [const], 3 int64
        ret %0 int64
  }
```

非可选 `var_fn` 的 `-O1` 终态：

```
        move %f func(int64)int64, @twice func(int64)int64
        %0 = call %f func(int64)int64, 3 int64
        ret %0 int64
```

`-O2` 终态：`%0 = call @twice [const], 3 int64` / `ret %0 int64`。

</details>

---

<details>
<summary>📌 示例：可选函数 var `f!(3)` 的 O2 三步折叠</summary>

用户给定的具体用例（探针 `/tmp/i8/p10_optfn.kl`），直观说明「O2 会变成直接 call 吗」——**会**，
且 `f!` 的 unwrap（nil 检查 cast）被整个折掉；两路径运行都得 `6`（含 `KOALA_JIT=0`）。

```koala
type IntFn = func(int) int
func twice(v int) int { return v * 2 }

func var_fn() int {
    var f IntFn? = twice   // 只赋值一次的可选函数 var
    return f!(3)
}
```

初始 IR（`f!` 就是一条可选→非可选的 cast，带 nil 检查）：

```
%f = local (func(int64)int64)?
move %f (func(int64)int64)?, @twice func(int64)int64
%0 = cast %f (func(int64)int64)? to func(int64)int64   // f!
%1 = call %0 func(int64)int64, 3 int64                 // 间接调用
ret %1 int64
```

**O2 三步：**

① `build_ssa` 重命名：`f` 单 store，读点（cast 操作数）替换为所存值 `@twice`，local `%f` 与其 move
变只写/无用 → DCE 删除。cast 操作数已是函数符号、类型也成非可选（licm 阶段实测）：

```
%0 = cast @twice func(int64)int64 to func(int64)int64
%1 = call %0 func(int64)int64, 3 int64
ret %1 int64
```

② de-ssa 清理 `fold_func_unwrap()`：cast 源/目标同原型（恒等），函数符号**永不为 nil**，unwrap 可证明
多余 → 折掉，`%0` 并入 `@twice`。

③ callee 为已知常量函数 → 标 `[const]`，终态：

```
%0 = call @twice [const], 3 int64
ret %0 int64
```

**O1 终态对照**（保留 local + unwrap nil 检查 + 间接调用）：

```
%f = local (func(int64)int64)?
move %f (func(int64)int64)?, @twice func(int64)int64
%0 = cast %f (func(int64)int64)? to func(int64)int64
%1 = call %0 func(int64)int64, 3 int64
ret %1 int64
```

**安全性与边界**：`f` 单赋值、koala 无闭包捕获/取地址/按引用 → 不可能被别名改写或置 nil，故 `f!` 必然
非 nil、callee 必然 `@twice`，去虚化 + 折 unwrap 按定义正确。若 `var f IntFn? = nil`（或可能为 nil），
O2 不折、保留 unwrap 的报错/panic 语义；若多次赋值，O2 按到达该调用点的定义解析（见 p9）。

</details>

---

<details>
<summary>📌 示例：非可选单赋值 var `f(3)` 与多赋值 var `g(3)`</summary>

**例 A：非可选单赋值 var**（探针 `/tmp/i8/p11_nonopt.kl`）——无 unwrap，仅去虚化差异；两侧都得 `6`。

```koala
type IntFn = func(int) int
func twice(v int) int { return v * 2 }

func var_fn() int {
    var f IntFn = twice   // 只赋值一次的非可选 var
    return f(3)
}
```

`-O1` 终态（保留 local + 间接调用）：

```
%f = local func(int64)int64
move %f func(int64)int64, @twice func(int64)int64
%0 = call %f func(int64)int64, 3 int64
ret %0 int64
```

`-O2` 终态（SSA 重命名喂入函数符号 → 直调 `[const]`）：

```
%0 = call @twice [const], 3 int64
ret %0 int64
```

**例 B：多赋值 var**（探针 `/tmp/i8/p9_multistore.kl`）——O2 按**到达定义**解析，不会误用先前的值；两侧都得 `9`。

```koala
type IntFn = func(int) int
func twice(v int) int { return v * 2 }
func thrice(v int) int { return v * 3 }

func f() int {
    var g IntFn = twice
    g = thrice          // 第二次赋值
    return g(3)
}
```

`-O1` 终态（`g` 两次 store、可变 → 保留间接调用）：

```
%g = local func(int64)int64
move %g func(int64)int64, @twice func(int64)int64
move %g func(int64)int64, @thrice func(int64)int64
%0 = call %g func(int64)int64, 3 int64
ret %0 int64
```

`-O2` 终态（调用点的到达定义是 `@thrice`，直调它而非 `@twice`）：

```
%0 = call @thrice [const], 3 int64
ret %0 int64
```

两例与可选 `f!(3)` 例同理：O2 更强但语义一致；多赋值下 O2 仍按 reaching-definition 正确去虚化，
并非「只看单定义就乱折」。

</details>

---

<details>
<summary>🔍 根因</summary>

- **-O1 的去虚化门槛是 immutable**：`src/klr/opt/inline.c:376-388` 的 `resolve_func_value()`
  要求 `klr_is_immutable(val) && val->def_count == 1` 且唯一定义是 `move %v, @func`，才把 local
  换成函数符号（`direct_callee()` 据此内联/直调）。`var` 是可变 local → 不解析 → 保持间接调用。
- 因此 `-O1` 的 unwrap cast 操作数始终是 `%a`（local），`const_copy_prop.c:1432-1441` 的
  「函数 unwrap 折叠」分支（要求操作数是 func/extfunc 符号）永不触发。
- `type_allowed_to_prop()`（`const_copy_prop.c:16-31`）对 func 类型返回 0，通用拷贝传播也不接手；
  int 的 `var` 走的是「同一基本块内字面量常量传播」（`const_copy_prop.c:1292-1300`，口径注释见
  `:1533-1543`），故 `var_int` 两条路径一致。
- **-O2 只看单一定义**：SSA 重命名把单 store 的 var 读点直接替换为所存的值（函数符号），与 local
  是否可变无关；随后 de-ssa 清理 pass `ssa_copy_prop.c` 的 `fold_func_unwrap()` 消掉同原型 cast，
  call 变直接并带 `[const]`。

</details>

### 修复方案

---

<details>
<summary>✅ 定方向 A（2026-12-27）：SSA 更强·不修</summary>

**用户裁定：不修，说明清楚即可。** 本质是 SSA 比传统 opt 强，非正确性问题：

- 单赋值 var 的每个读点在 SSA 里唯一到达那一次 store，重命名成函数符号是「按定义」正确的，
  去虚化天然成立；O1 的 immutable 门槛只是非 SSA 管线为寄存器分配/生命周期做的保守限制。
- **「单定义」判据在 koala 里可靠**（无逃逸隐患）：
  - 闭包不能捕获 local——`test/test-kl/test_lambda_error.kl`（`not koalac`）中 `mutable_capture`/
    `local_capture` 均报 `lambda variable captures are not implemented yet`，编译期拒绝；
  - 语言无取地址 / 按引用传参（手册 `&` 仅 trait 绑定与位运算）；
  - 故 local var 函数值无法经别名改写，写入只有显式 `move` store，SSA `def_count`/重命名计数完整。
- **多赋值仍正确**（探针 p9）：`var g IntFn = twice; g = thrice; return g(3)` 两侧均输出 9——
  O1 保留间接 `call %g`，O2 按到达定义直调 `call @thrice [const]`（是 thrice 不是 twice）。
- 与项 8 其余机制一致：均为「良性强度差、语义一致」，运行输出全对齐。

落点：O1/O2 代码均不改；`test_ssa_func_unwrap.kl` var_unwrap CHECK 继续锁定分歧（同 gh-168）；
不新增测试。方向 B（放宽 O1）/C（降 O2）均不取——B 无收益且 O1 保守限制有其寄存器分配理由，
C 白丢优化且与 SSA 语义相悖。

</details>

---

<details>
<summary>🧪 建议测试</summary>

- 若取 B：把 `test_ssa_func_unwrap.kl` 的 var_unwrap OPT CHECK 改成与 SSA 相同（cast 消失 + 直接常量 call），
  并补 `var_fn`（非可选）双 RUN 对拍；
- 逃逸守卫用例：var 函数值被闭包捕获 / 取地址 / 多次赋值后，两条路径都必须保留间接调用与 nil 检查；
- 运行侧沿用 `test_func_unwrap_o2.kl`（三 RUN）确认语义不变。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](issue-gh-166.md) 项 3（函数 unwrap 折叠）实施时发现；亦属项 8「var 拷贝转发」抽查范围。
- [gh-169](../issue-gh-169.md)、[gh-170](issue-gh-170.md)：同批发现的两个独立问题（gh-170 已随 gh-166 项 6 定方向 A 并归档）。

</details>