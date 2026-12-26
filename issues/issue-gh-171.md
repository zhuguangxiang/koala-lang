# gh-171. 单赋值 var 的函数值：-O2 去虚化并折 unwrap，-O1 保留间接调用（immutable 门槛）

← 返回 [问题列表](issues.summary.md)

- [ ] 待议：方向 A（认可差异、登记不修）/ B（放宽 -O1 `resolve_func_value` 到单定义可变 local）/ C（降 -O2，不建议）
- [ ] 实现：按定案方向统一「单赋值 var 函数值」的去虚化与 unwrap 折叠口径
- [ ] 回归：var_unwrap / var_fn 双 RUN 对拍按定案更新；补逃逸守卫用例（闭包捕获 / 取地址 / 多次赋值）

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
<summary>🔧 待议</summary>

- 方案 A（认可差异，登记不修）：SSA 单一定义天然强于「immutable + 单定义」，`-O1` 保持现状；
  本单作为已知差异跟踪，`test_ssa_func_unwrap.kl` 的 var_unwrap CHECK 继续锁定分歧（类似 gh-168 的处理）。
- 方案 B（把 -O1 提上来）：放宽 `resolve_func_value()` 到「唯一定义为 `move %v, @func` 的可变 local」，
  让 -O1 也去虚化。需先排除逃逸情形（取地址、闭包捕获、按引用传参、别名写入），并复核 `-g`
  名字保留（`simple_ra_enabled()`，见 done/issue-168）不受影响。
- 方案 C（把 -O2 降回去）：`fold_func_unwrap()` 仅在来源 immutable/let 时折 —— 白丢优化且与 SSA
  语义相悖，不建议。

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
- [gh-169](issue-gh-169.md)、[gh-170](issue-gh-170.md)：同批发现的两个独立问题。

</details>