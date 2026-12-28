# 88. class 转 trait 测试发现的问题（崩溃已修复；剩字面量期望类型与待确认项）

← 返回 [问题列表](issues.summary.md)

- [x] 1️⃣ `let` 声明的可选 trait 变量再用 `!` 取值编译器中止 —— 已修复（2026-12-28 复测）
- [x] 2️⃣ 可变参数 `...Trait` 接收类实例 VM 崩溃 —— 已修复（同上）
- [ ] 3️⃣ tuple 字面量不按期望类型构造（待讨论；修复不得违背泛型不变性）
- [ ] 4️⃣ trait 值不能用 `==`（待确认）
- [ ] 5️⃣ `if` 表达式不能直接作为调用实参（待确认）
- [ ] 6️⃣ `?.` 未实现
- [x] 🧬1 泛型可变参数 `...T` 类型推断 —— 已修复（同上）
- [x] 🧬2 有约束泛型可变参数接收类实例 VM 崩溃 —— 已修复（同上）
- [x] 🧬3 `let x Trait? = <泛型调用>` 后 `x!` 编译器中止 —— 已修复（同上）
- [ ] 🧬4 `= expr` 函数体不把返回类型传给 list / dict 字面量
- [x] 🧬5 `enumerate` / `zip` —— 已实现（同上）

> 来源：`docs/Koala_TODO.md` §90（2026-11-10，待修 / 待确认）
> 复测：2026-12-28，koala 0.579.0 (build 606)。6/11 项已修复；剩 2 项字面量期望类型缺陷（3️⃣、🧬4）
> + 3 项待确认 / 未实现（4️⃣、5️⃣、6️⃣）。已修复项均在默认 / `++ -O` / `KOALA_JIT=0` 三种模式通过。

---

### 详细描述

<details>
<summary><b>📌 测试基础</b></summary>

覆盖局部变量、参数、返回值、字段、全局变量等 **65 种写法**，通过的场景已固化为
`test/test-run/test_class_to_trait.kl`；泛型补测覆盖 **80 种写法**，固化为
`test/test-run/test_generic_class_to_trait.kl`。2026-12-28 复测用 `/tmp/issue88/` 下的最小复现脚本
（11 项逐条复测 + 7 个变体 + 26 个不变性探针），未改动仓库代码。

</details>

<details>
<summary><b>🔄 2026-12-28 复测总表</b></summary>

koala 0.579.0 (build 606)；已修复项均在默认、`++ -O`、`KOALA_JIT=0 koala ++ -O` 三种模式通过。

| 项 | 写法 | 原结果 | 现状 |
|---|---|---|---|
| 1️⃣ | `let a Animal? = Dog()` 后 `a!` / `let b = a!` / 初值为 Dog 或 Pet 变量 | 编译器中止（isel.c:934） | ✅ 已修复 |
| 2️⃣ | `names(Dog(), Cat())`（`...Animal`），混合 / 单实参 | VM 崩溃 | ✅ 已修复 |
| 3️⃣ | `let t (Animal, int) = (Dog(), 1)`；返回 `(Animal, int)` 的 `return (Dog(), 1)` 与 `= (Dog(), 1)` | 编译报错 | ❌ 仍复现 |
| 4️⃣ | 两个 `Animal` 值 `a == b` | `==` 未定义 | ❌ 仍复现（待确认） |
| 5️⃣ | `show(if b { Dog() } else { Cat() })` | 语法错误 | ❌ 仍复现（待确认） |
| 6️⃣ | `a?.name()` | 未实现 | ❌ 仍复现 |
| 🧬1 | `va(1, 2)` 推断 `...T` | 编译器中止（NYI） | ✅ 已修复 |
| 🧬2 | `va_bound[Animal](Dog(), Cat())` | VM 崩溃 | ✅ 已修复 |
| 🧬3 | `let a Animal? = ident(Dog())` 后 `a!` | 编译器中止 | ✅ 已修复 |
| 🧬4 | `func rl() list[Animal] = [Dog()]`，dict 同理 | 编译报错 | ❌ 仍复现 |
| 🧬5 | `enumerate([1, 2])`、`zip` | not found | ✅ 已实现 |

</details>

<details>
<summary><b>1️⃣ 编译器中止：`let` 声明的可选 trait 变量再用 `!` 取值（✅ 已修复）</b></summary>

```kl
let a Animal? = Dog()
print(a!.name())        // 或 let b = a!
```

`isel.c:934` `isel_lower_cast` 断言 `ts_symbol_is_trait(src_ts) && ts_symbol_is_klass(dst_ts)` 失败。

**原因**：const-copy-prop 把 `cast %a Animal? to Animal` 中的 `%a` 换成了初值 `%1 = make_intf ... to Animal`，得到 `cast %1 Animal to Animal`（源与目标是同一个 trait），而 isel 只接受 trait → class 的 cast。

`let a Animal? = d`（`d` 是 `Dog`）、`let a Animal? = p`（`p` 是 `Pet`）同样中止。`var` 声明、`if let` 取值正常。

**方向**：isel 把同类型的 cast 当 move，或 const-copy-prop 不产生同类型 cast。

**2026-12-28 复测：✅ 已修复**。`print(a!.name())`、`let b = a!`、`let a Animal? = d`（`d` 是 `Dog`）、
`let a Animal? = p`（`p` 是 `Pet`）全部输出正确，三种模式通过。属值层面转换，不涉及泛型协变
（见「泛型不变性验证」）。

</details>

<details>
<summary><b>2️⃣ VM 崩溃：可变参数 `...Trait` 接收类实例（✅ 已修复）</b></summary>

```kl
func names(xs ...Animal) str {
    var s = ""
    for x in xs { s += x.name() }
    return s
}
names(Dog(), Cat())     // _eval_frame 断言 callable->tag 失败
```

可变参数被打包为 `build_intern @tuple, %0 Dog`，类型 `tuple<Dog>`，元素**没有** `make_intf` 成 `Animal`；体内按 intf 调用 `x.name()` 时崩溃。

只调用 `xs.len()` 不崩；实参已是 `Animal` 值时正常；混合（`names(a, Cat())`）也崩溃。

**方向**：`handle_valist_and_dfl_args()` 构造的 tuple 按可变参数的元素类型转换每个元素（与 list/dict 字面量的 `literal_item()` 相同）。

**2026-12-28 复测：✅ 已修复**。`names(Dog(), Cat())` → `dogcat`；混合实参 `names(a, Cat())`、
单实参 `names(Dog())` 也正常，三种模式通过。IR 确认实现为逐元素 `make_intf` 后重建 tuple
（`build_tuple %3 Animal, %4 Animal`），是值转换而非把 `tuple[Dog]` 当 `tuple[Animal]`，符合不变性。
注意：调用处类型注解仍是旧的 `tuple[Dog, Cat]`，见文末「附带发现」。

</details>

<details>
<summary><b>3️⃣ tuple 字面量不按期望类型构造（待讨论；❌ 仍复现）</b></summary>

`let t (Animal, int) = (Dog(), 1)` 编译报错（§89 已记），但 `let (a Animal, n int) = (Dog(), 1)` 与 `(a, n) = (Cat(), 2)` 正常，返回类型 `(Animal, int)` 的函数 `return (Dog(), 1)` 也报错。

**是否让 tuple 字面量按期望类型逐元素转换，待讨论。**

**2026-12-28 复测：❌ 仍复现**，并按泛型不变性重新定性：

- 报错本身符合不变性：`tuple[Dog, int]` ≠ `tuple[Animal, int]`，**已定型值**的赋值 / 返回理应拒绝
  （探针 v6 / v23 确认：`let t = (Dog(), 1)` 变量赋给 `(Animal, int)`、`return t` 均被正确拒绝）。
- 真正的缺陷是**字面量**在这些上下文没拿到期望类型：`return [Dog()]`（block 体）、调用实参、
  `extend` 都会按期望类型构造字面量，tuple 字面量与 `= expr` 体却没有——是不一致性 bug，不是变体化 bug。
- 最新报错：`Types of two sides are not matched. lhs: tuple[Animal, int64] =/= rhs: tuple[Dog, int64]`；
  `= expr` 体报 `type of expr 'tuple<Dog;int>' does not match func ret-type 'tuple<Animal;int>'`。
- 解构 `let (a Animal, n int) = (Dog(), 1)`（函数内）正常，是逐元素值转换，已有回归
  `test/test-run/test_tuple_decl_trait.kl`；顶层解构报 `expected an identifier` 是通用解析限制，
  与 trait 无关（见文末「附带发现」）。

**修复方向约束**：只能做「按期望类型构造」（与 list/dict 字面量相同），**不得**实现成
「`tuple[Dog,int]` 可赋值给 `tuple[Animal,int]`」的子类型放宽——那会违背不变性，
并错误放行 v6 / v23 这类已被正确拒绝的场景。

</details>

<details>
<summary><b>4️⃣ trait 值不能用 `==`（待确认）</b></summary>

两个 `Animal` 值 `a == b` 报 "operator '==' is not defined in type 'Animal'"。

设计上每个 class 自动遵循 `Equatable`（identity 默认），但 **trait 类型本身不带 `__eq__`**。是否让所有 trait 值支持 `==` / `!=`（按值自身类型的 `__eq__`），**待确认**。

**2026-12-28 复测：❌ 仍复现**，仍报 "operator '==' is not defined in type 'Animal'"。

</details>

<details>
<summary><b>5️⃣ `if` 表达式不能直接作为调用实参（待确认）</b></summary>

`show(if b { Dog() } else { Cat() })` 语法错误（与 trait 无关）；`let x = if ...` 和 `func f() T = if ...` 可用。是否放开，**待确认**。（同 [#63](issue-63.md) 第 5 项。）

**2026-12-28 复测：❌ 仍复现**，仍报 `expected expr, expr-list or ')'`。

</details>

<details>
<summary><b>6️⃣ `?.` 未实现（已知；❌ 仍复现）</b></summary>

`a?.name()` 报 "not supported yet, use 'if let' or '!.'"。

**2026-12-28 复测：❌ 仍复现**，报错不变。

</details>

<details>
<summary><b>🛡️ 泛型不变性验证（2026-12-28，26 个探针）</b></summary>

koala 泛型是**不变的（invariant）**：`list[Dog]` ≠ `list[Animal]`、`Box[Dog]` ≠ `Box[Animal]`、
`tuple[Dog,int]` ≠ `tuple[Animal,int]`；只允许**值层面**转换（Dog 值放进 Animal 槽位）与
**按期望类型构造字面量**。结论：**当前实现没有违背不变性的行为**。

**① 正确拒绝的协变尝试（16 例，不变性成立）**

| 探针 | 写法 | 结果 |
|---|---|---|
| v1/v2/v3 | `list[Dog]` 变量 → `list[Animal]` 参数 / 赋值 / 跨函数返回 | ❌ 拒绝 |
| v7/v15 | `dict[str,Dog]` 变量 → `dict[str,Animal]` 赋值 / 参数 | ❌ 拒绝 |
| v6/v23 | 已定型 `tuple[Dog,int]` 变量 → `(Animal,int)` 赋值 / return | ❌ 拒绝 |
| v4/v5 | `Box[Dog]` → `Box[Animal]` 参数 / 赋值 | ❌ 拒绝 |
| v10/v24 | `DogGetter : Getter[Dog]`、`Box[Dog]` → `Getter[Animal]` | ❌ 拒绝 |
| v16 | 嵌套 `Box[list[Dog]]` → `Box[list[Animal]]` | ❌ 拒绝 |
| v19 | `list[Dog]` 变量 → `Iterable[Animal]` | ❌ 拒绝 |
| v20 | `Box[Dog]?` → `Box[Animal]?`（optional 下不变性同样成立） | ❌ 拒绝 |
| v9 | `list[any]` 变量 → `extend(Iterable[Animal])` | ❌ 拒绝 |
| v11 | `wrap(Dog())` 返回 `list[Dog]` → `list[Animal]` | ❌ 拒绝 |

**② 被接受但合法的转换（不是协变）**

| 类别 | 探针 | 说明 |
|---|---|---|
| 值槽位转换 | v21/v26、可变参数、字段等 | Dog 值 → Animal 槽（`make_intf`）；解构逐元素、`append` 元素、可变参数逐元素转换均属此类 |
| 字面量按期望类型构造 | v13/v14/v17/v18 | `take_list([Dog()])`、`xs.extend([Dog(),Cat()])`、`take_dict({"a":Dog()})`、`Iterable[Animal] = [Dog()]` 能过，是字面量直接构造成目标类型；对照：同样的值先存变量再传（v1/v9/v15/v19）全部被拒，证明是构造期转换而非协变后门 |
| optional 上行转换 | v8/v22/v25 | `Dog?`→`Animal?`、`A?`→`C?` 是设计内的值级转换（nil 检查下 unwrap→upcast→rewrap，回归 `test_intf_optional_upcast.kl`）；v20 证明其不放大到泛型实参 |

**③ 与本 issue 的关系**

- 已修复的 1️⃣2️⃣、🧬1/2/3/5 全部是值转换或推断补全，**不违背不变性**。
- 剩余的 3️⃣、🧬4 报错本身符合不变性；缺陷是期望类型没传给字面量，
  修复只能走「按期望类型构造」，不得引入子类型放宽（见修复方案）。

</details>

---

### 修复方案

<details>
<summary><b>🧬 泛型场景（2026-11-10 补测）</b></summary>

覆盖 **80 种**带泛型的写法（泛型函数 / 方法，有无约束；泛型类、泛型 trait 以 trait 实例化；局部变量、参数、返回值、字段、全局变量、容器、可选、嵌套），通过的已固化为 `test/test-run/test_generic_class_to_trait.kl`。2026-11-10 补测记录下列 5 项（§89 已记的不重复）；2026-12-28 复测：4 项已修复，仅剩 #4。

| # | 写法 | 当时结果 | 2026-12-28 复测 |
|---|---|---|---|
| 1 | 可变参数泛型 `func va[T](xs ...T)` 以 `va(1, 2)` 调用 | 编译器中止（类型推断未实现，与 trait 无关；`va[int](1, 2)` 正常） | ✅ 已修复，推断正常 |
| 2 | 带约束的可变参数 `va_bound[Animal](Dog(), Cat())`，函数内调用元素的方法 | VM 崩溃（与不带泛型的 `...Animal` 同源） | ✅ 已修复（与 2️⃣ 同源，逐元素 `make_intf`） |
| 3 | `let a Animal? = ident(Dog())` 后接 `a!` | 编译器中止（与不带泛型的 `let` 加 `!` 同源） | ✅ 已修复（与 1️⃣ 同源） |
| 4 | `func rl() list[Animal] = [Dog()]`，dict 字面量同理 | 编译报错；`{ return [Dog()] }` 正常，两种函数体不一致 | ❌ 仍复现（期望类型未传给字面量，非变体化问题） |
| 5 | `enumerate([1, 2])` | 报 "'enumerate' is not found"，手册说 `enumerate` / `zip` 可用 | ✅ 已实现，`enumerate` / `zip` 均正常 |

</details>

<details>
<summary><b>🧬 泛型场景细节</b></summary>

- **✅ 已修复（2026-12-28）——编译器中止：泛型可变参数 `...T` 的类型推断未实现**：原 `func va[T](xs ...T) int`
  以 `va(1, 2)` 调用即在 `parser_generic.c:126` `infer_tp_from_call()` 的 `TYPE_VA_LIST` 分支 `NYI()` 中止
  （与 trait 无关，普通 int 也中止）。现 `va(1, 2)` 推断正常，三种模式通过；`va[int](1, 2)` 仍正常。
- **✅ 已修复（2026-12-28）——VM 崩溃：有约束的泛型可变参数接收类实例**：原
  `func va_bound[T : Animal](xs ...T)` 以 `va_bound[Animal](Dog(), Cat())` 调用、体内 `x.name()` 时崩溃，
  与 2️⃣ 同源（打包 tuple 时元素未 `make_intf`）。现逐元素转换，三种模式通过，符合不变性。
- **✅ 已修复（2026-12-28）——`let x Trait? = <泛型调用>` 后 `x!`**：原触发 `isel.c:934` 编译器中止
  （`let a Animal? = ident(Dog())` 再 `a!.name()`），与 1️⃣ 同源。现正常，三种模式通过。
- **❌ 仍复现——`= expr` 函数体不把返回类型传给 list / dict 字面量**：

  ```kl
  func rl() list[Animal] = [Dog()]          // 报错：list<Dog> 不匹配 list<Animal>
  func rd() dict[str, Animal] = {"a": Dog()} // 同样报错
  func rb() list[Animal] { return [Dog()] }  // 正常
  ```

  两种函数体对字面量的期望类型处理不一致；`= expr` 体应与 `return` 一样调用 `parse_literal_as_expected()`。
  2026-12-28 复测仍复现。注意：报错本身符合不变性（`list[Dog]` ≠ `list[Animal]`），缺陷只是期望类型
  没传给字面量；修复只能走「按期望类型构造」，见下方「不变性约束下的修复方向」。

- **✅ 已实现（2026-12-28）——`enumerate` / `zip`**：原手册 Branching and Loops 写 "Top-level iteration
  combinators `enumerate` and `zip` are available"，实际报 "'enumerate' is not found"
  （`libs/std/builtin/enumerate.kl`、`zip.kl` 中的定义曾是注释）。现 `libs/std/builtin/enumerate.kl`
  已是真实现，`for (i, v) in enumerate([1, 2])` 与 `zip([1, 2], [3, 4])` 均正常，三种模式通过。

</details>

<details>
<summary><b>🧭 不变性约束下的修复方向（3️⃣ 与 🧬4）</b></summary>

两项剩余缺陷都是「期望类型未传给字面量」，修复必须保持在不变性框架内：

- ✅ **允许**：解析期把期望类型传给字面量，直接按目标类型构造、逐元素转换
  （`parse_literal_as_expected()` / `literal_item()` 机制）。构造出的值就是 `tuple[Animal,int]` /
  `list[Animal]`，不涉及协变。现有同机制场景：`return [Dog()]`（block 体）、调用实参、
  `xs.extend([...])`、`let ys list[Animal] = [d]`。
- ⚠️ **禁止**：实现成「`tuple[Dog,int]` 与 `tuple[Animal,int]`、`list[Dog]` 与 `list[Animal]`
  之间可赋值 / 可返回」的子类型放宽。探针 v1–v7 / v16 / v19 / v20 / v23 / v24 确认这些拒绝
  是正确的，放开会破坏不变性。
- 具体落点：
  - 3️⃣：tuple 字面量在 `let` 声明、`return`、`= expr` 体接受期望类型，逐元素构造；
  - 🧬4：`= expr` 函数体与 `return` 一样调用 `parse_literal_as_expected()`，消除两种函数体的不一致。

</details>

<details>
<summary><b>📎 附带发现（不属于本 issue，待另立条目）</b></summary>

2026-12-28 复测的新发现，与 class 转 trait 无直接关系，建议按 gh- 编号规则另立 issue：

1. **可变参数调用处 IR 类型注解陈旧**：逐元素 `make_intf` 重建 tuple 后，call 注解仍是原元素类型。
   复现 IR：`%5 = build_tuple, %3 Animal, %4 Animal` 之后 `call @names, %5 std/builtin.tuple[Dog, Cat]`。
   运行正确（被调方按 `...Animal` 读元素），但 IR 类型与值不一致，可能误导后续优化 / 验证 pass。
2. **混合 list 字面量推断为 `list[any]`**：`[Dog(), Cat()]` 推断成 `list[any]` 而非共同 trait
   （v9 报错暴露：`expected 'Iterable[Animal]', but got 'list[any]'`）。推断策略问题，与不变性无关。
3. **顶层 tuple 解构不支持**：`let (a, n) = (1, 2)` 写在顶层报 `expected an identifier`，
   函数内同样写法正常。通用解析限制，与 trait 无关。

</details>