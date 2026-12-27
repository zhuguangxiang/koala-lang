# gh-169. @intrinsic 内建 len/hash 当函数值调用 panic：unreachable code executed

← 返回 [问题列表](issues.summary.md)

- [ ] 待议：修复方向 A（值调用也做 intrinsic 降级）/ B（补 @native 实现）/ C（编译期拒绝取作值）
- [ ] 实现：`len`、`hash` 当函数值调用可用（含可选函数 unwrap 后调用）
- [ ] 回归：test-run 三 RUN（默认 / `-O2` / `KOALA_JIT=0`）+ test-ir 降级对拍 + `@native` 的 `round` 对照用例

### 详细描述

---

<details>
<summary>📋 现象</summary>

`@intrinsic` 内建函数（`len`、`hash`）取作函数值后间接调用，运行时 panic：

```
Error: unreachable code executed
```

直接调用正常。与优化级别、是否内联、是否 unwrap 无关：`-O1` / `-O2` / `KOALA_JIT=0` /
`--no-inline` 表现一致。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
type LenFn = func(Sized) int

func main() {
    print(len("abcd"))      // 4，正常
    let f LenFn = len
    print(f("abcd"))        // Error: unreachable code executed
}
```

`hash` 同样：

```koala
type HashFn = func(any) int

func main() {
    let h HashFn = hash
    print(h(1))             // Error: unreachable code executed
}
```

对照组：`@native` 内建当值可用 —— `let r RoundFn = round; print(r(1.5))`
（`type RoundFn = func(float) float`）输出 `2`。

</details>

---

<details>
<summary>🔍 根因</summary>

`libs/std/builtin/__builtin__.kl:98-99`（`len`）与 `:113-114`（`hash`）标的是 `@intrinsic`，
函数体为空 `{}`。`@intrinsic` 只在**直接调用点**被降级为专用 IR 指令，函数本身没有可执行实现：

| 写法 | 终态 IR | 结果 |
|---|---|---|
| `len("abcd")` | `%1 = len %0 std/builtin.Sized` | 4 |
| `f("abcd")`（f 绑定 len） | `%1 = call @len [path = 'std/builtin'], %0 std/builtin.Sized` | panic |

即值调用路径没有等价的 intrinsic 降级，真实 call 落到空体编译出的 `unreachable`。
`@native`（`round`/`floor`/`ceil`/`pow_*`）有 C 实现，故值调用正常。

</details>

---

<details>
<summary>💥 影响范围</summary>

模块级 `@intrinsic` 函数目前恰好是 `len` 与 `hash` 两个（`libs/std/builtin/` 内其余 `@intrinsic`
都是内建类型的方法/运算符，走另一套分派）。凡把这两个函数当一等值传递的场景都受影响：
回调、高阶函数、函数值表、可选函数 unwrap 后调用等。

</details>

### 修复方案

---

<details>
<summary>🔧 待议</summary>

- 方案 A：值调用路径也做 intrinsic 降级 —— callee 传播为 `@intrinsic` 符号时，把 call 改写成对应专用指令（与直接调用同一套 lowering）。
- 方案 B：给 `len`/`hash` 补 `@native` 实现（或原生兜底 body），让函数对象本身可调用；直接调用仍走专用指令快路径。
- 方案 C：编译期拒绝把 `@intrinsic` 函数取作值（明确报错），把限制显式化 —— 体验最差，但与现状语义一致。

倾向 A 或 B；C 仅作兜底。

</details>

---

<details>
<summary>🧪 建议测试</summary>

- `test/test-run/`：`len`/`hash` 当值调用（含可选 unwrap 后调用）在默认 / `-O2` / `KOALA_JIT=0` 三 RUN 下输出正确；
- `test/test-ir/`：值调用降级后的 IR 与直接调用一致（若取方案 A）；
- 对照用例：`@native` 的 `round` 当值调用保持可用。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](done/issue-gh-166.md) 项 3（函数 unwrap cast 折叠）补用例时发现：原打算用
  `let f LenFn? = len; f!("abcd")` 做 extfunc unwrap 的运行用例，撞到本问题，遂改用 koala 函数，
  extfunc 形状只在 IR 层对拍（`test/test-ir/test_ssa_func_unwrap.kl`）。
- 既有缺陷，非 gh-166 引入（无 unwrap、`--no-inline` 同样复现）。

</details>