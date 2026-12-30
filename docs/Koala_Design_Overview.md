# Koala 语言设计文档

> 本文档基于 Koala 作者的设计决策与代码库评审整理，覆盖语言核心、标准库、官方库与性能现状。
> 所有结论均为作者已确认的定案，未公开部分（并发细节、JIT）仅标注存在，不做推测。

---

## 1. 三条最高设计原则

Koala 的每一个设计决策都可以向上追溯到这三条原则：

1. **静态强语言中的 Python** —— 语义直觉对齐 Python（插入序 dict、dunder 协议、便利方法），但以静态强类型在编译期守门。
2. **没有秘密隐藏的** —— 语言对用户零暗角：内建类型在标准库源码中声明，编译器行为（slice 补全、自动遵循）在 LRO / 方法表中可见。
3. **简洁是必须的** —— 简洁同时约束 API 表面**和编译器实现**：不为表面的统一引入隐藏机制（豁免检查、桩代码等）。

---

## 2. 类型系统

### 2.1 `any`：空根，完全不透明

- `any` 是空的根 trait，**不声明任何方法**。
- any 型变量**不能执行任何运算**（包括 `==`），必须先窄化（isinstance）后使用。
- 静态类型不同的值比较（如 `1 == "abc"`）是**编译错误**——相等性由编译器全程保证。

### 2.2 根契约：自动遵循 + identity 默认

`Equatable[T]` / `Hashable` / `Printable` 保持**分立**的泛型 trait，普适性在**遵循层**实现：

- 编译器**自动让每个 class 遵循**这三个 trait，并插入 identity 默认实现：
  - `__eq__` = 指针比较
  - `hash()` = 指针派生
  - `__str__` = `Foo@0x7fXXXX`（Java toString 风格）
- identity 默认使哈希契约自洽：同一性相等 ⟹ 同一指针 ⟹ 同一 hash，零特判。
- 可变容器按 identity 哈希**结构上永远安全**（指针不随内容变化），无需 Python 式的 unhashable panic。容器类型不声明 `hash()`，走 identity 默认——语义定性为**实际不可哈希**：容器硬做 dict 键时语法放行、运行不 panic，但键是"这个对象"（identity）而非"这份内容"，内容寻址不可达；不做 Python 式的保姆拦截（unhashable TypeError），责任归使用者。
- 内建值类型（int64 / uint64 / float64 / bool / str）覆写三件套为值语义。其中 int / float / bool 声明 `hash()` 仅为模板可见性（builtin 是用户的代码范本），VM 实际走默认实现——零装箱使同一性即值相等，identity 默认天然正确；str 为真值语义。
- 覆写 `__eq__` 而不覆写 `hash()` → 编译器警告。
- 自动遵循在 LRO 中可见，无隐藏。
- `Equatable` is added only to a class that does not have it yet, directly or through another trait,
  found by a recursive walk of its bases: `int8 : Comparable[int64]` has `Equatable[int64]` and gets
  no `Equatable[int8]`. The default `__eq__` and `__ne__` take the type argument of that `Equatable`:
  `class Age : Comparable[int]` gets `__eq__(other int)`, and `class Plain` gets `__eq__(other Plain)`.

**为什么不合并进 any**：合入非泛型的普适 `any` 会强制 `other any` 签名，需要豁免不变检查 + intf-table 桩代码两个隐藏机制，违背"无隐藏特性"。保持泛型 trait 则每个类型实例化独立槽位（如 `Equatable[int64].__eq__(other int64)`），类型精确、零桩、零豁免。

**根契约的定位**：Java 的问题是把根类型与三大契约焊死在一个具体神类 `Object` 里——equals(Object) 类型擦除、所有类型强制继承绑定。Koala 的解法是拆解：**空 trait `any` + 三个独立的泛型 trait（Equatable[T] / Hashable / Printable）**——any 只做普适父类型，不承载任何方法；三契约分立、类型精确、自动遵循，而默认实现沿用 Object 的 identity 语义（引用相等、指针哈希、`Foo@0x...`）。这就解决了 Java class Object 的全部问题，差别只在容器：Java 集合覆写了 equals/hashCode 为内容语义，Koala 容器保持 identity 语义贯彻到底。

**这一设计根治了 Java 的 equals(Object) 顽疾**：

| Java 的痛 | Koala 的解 |
|-----------|-----------|
| equals 入参被 Object 锁死 | intf-table 槽位类型精确，编译器全程检查 |
| 每个实现手写 instanceof boilerplate | 一行不用写 |
| 普适性靠继承锁死签名 | 自动遵循，签名不损失 |

### 2.3 泛型参数自动获得三契约

`Map[K, V]` 等泛型中的 K / V 因万物自动遵循而**默认可用** `hash()` / `__eq__` / `__str__`——dict 对键的哈希与相等判定走 K 的 intf-table 槽位，**无需任何约束声明**。

### 2.4 其他类型机制

- **联合类型**：所有成员必须是 final class，不允许 trait 成员。
- **可选类型**：`T?`。
- **构造函数**：偏好联合类型参数的单一 `__init__`，不用静态工厂方法族。
- **带默认值的参数**：省略类型注解。
- **变量声明**：支持默认值与**类型推导**——有初始化表达式即可省略类型注解。
- **Tuple destructuring (decided 2026-10-27)**: `let (a, b) = t` / `var (a, b) = t`, with `_` to skip an element. Types are inferred from the tuple; each name may optionally carry a type (`let (a int8, b int?) = (1, nil)`), which is the expected type of that element, following single `let` (per-field annotations, as in Kotlin, rather than a whole-pattern type). The value must be a tuple with exactly as many elements, names must be distinct, and at least two names are required. Locals only for now; nested patterns are not supported. Implemented as its own `TupleDeclStmt`: the value is evaluated once, then each element is read with `seq.get` and converted to the variable's type, sharing `build_unpack_vars()` with `for` unpacking.
- **The element type of a collection literal (2026-11-08)**: a list literal's element type is the lub of its elements; a `nil` element or an optional element makes it optional (`[1, nil]` is `list[int?]`), and only `nil`s give `list[any?]`. An expected type wins when every element fits it: an argument, a keyword argument, the right side of an assignment, a typed `let` or a `return` gives `["a", 1]` the type `list[any?]` where a `list[any?]` is expected, and `{"id": 1}` the type `dict[str, any?]`; a literal nested in one takes the element type in turn (`[["a", 1]]` as a `list[list[any?]]`). This does not loosen invariance: the literal is new and nothing else refers to it, while a variable keeps its type (`let a = ["a", 1]` stays a `list[any]` and is still rejected as a `list[any?]`). A type parameter is never given to the elements; it is inferred from them. Implemented by `find_lub` and `parse_literal_as_expected`. A trait element type works the same way (2026-11-10): `[Dog()]` as a `list[Animal]` and `{"d": Dog()}` as a `dict[str, Animal]` convert each element when the literal is built (§4, "只转换值，不转换类型"). The lub of two classes is `any`, not a trait they share: `[Dog(), Cat()]` alone is a `list[any]`. A tuple literal takes no element type from a trait: `(Dog(), 1)` is not an `(Animal, int)`.
- **`= expr` function bodies (decided 2026-11-08)**: only an `= expr` body returns its value and, without a declared return type, gives the function that type. A block body is statements: a block of one expression neither infers a return type nor returns its value, so `func log(m str) { write(m) }` returns nothing whatever `write` returns, and matches a trait method without a return type. The parser marks the form (`FuncDeclStmt.is_expr_body`, set by the `func_proto_decl '=' value_expr` rule), since both forms build the same body vector; `parse_func_decl()` and `emit_ir_func_decl()` take the single-expression path only for it. A function with a return type whose end can be reached is an error ("missing return"): `emit_ir_func_decl()` walks the CFG from the entry, following only the taken edge of a branch on a constant and stopping at `panic()` / `unreachable()` (`Koala_TODO.md` §86).
- **泛型自动推导**：泛型类型参数由编译器从调用实参推断，调用侧无需手写类型实参；不从期望类型推断（§4）。
- **Generic methods (2026-11-08)**: a method may declare type parameters of its own, e.g. `func pass[T](x T) T`, with bounds (`func same[T : Equatable](a T, b T) bool`), as a static method (`static func make[T](x T) T`), and in a generic class (`Cell[T]` with `func pair[U](u U) (T, U)`). Type args are inferred from the call args as for generic functions, or written out (`b.pass[int](1)`, `Box.make[int](7)`, `pkg.ident[int](3)`), and a generic method may call another through `self`; a generic class is constructed either way too (`Cell(5)` / `Cell[int](5)`). A method is never routed to a specialized function by its mangled name: its instance is keyed by its class (`Box.pass<int64>`), so a top-level `pass_int64`, or a method of the same name in another class, is not taken for it. Generic methods always use type erasure: no IR clone is made, and `@specialized` on a method is ignored (§7.4). They work across packages: when a klc is loaded, the owner of a method's type parameter is the method being loaded, recorded on each fixup, because a method is not a top-level symbol of its package and a top-level function of the same name is a different symbol. A generic method is not checked against a trait's declaration (§4). Covered by test-run/test_generic_method.kl (same module) and test-run/test_ext_generic_method.kl (from test_pkg/pkg_generic_method).
- **手动泛型展开**：`@specialized` 注解按放置位置分流——挂在具体声明上映射（`list[int64]` → `int64list`），挂在泛型类 / 泛型函数上由编译器生成特化声明；实例化无论显式书写或推断所得，注解即开关，未关联则擦除（见 §7.4）。

### 2.5 Null 安全与值表示

- **无 null**：语言中不存在 null，可选值用 `T?` 表达——从根上消灭 NullPointerException 这一问题类别。`nil` 在 IR 中为 `none` 值，打印为 `none`。
- **分支自动窄化（flow-sensitive smart cast）**：`if v != nil { ... }` 块内、`if v == nil { return }` 之后，`v` 自动窄化为 `T`，可直接参与运算；窄化随作用域精确进出（裸块、嵌套、死代码、对 `var` 重新赋值都正确失效），IR 下降为 `cast T? to T`。诊断区分“optional type cannot be used with '+' operator”（未窄化）与“…when value is nil”（已判 nil 分支内）。
- **if let / while let 自动解包**：`if let v = expr { ... } else { ... }` 绑定**不可变**量 v（else 分支不可见 v）；`while let next = curr.next { ... }` 循环解包。解包即窄化，零运行时代价。
- **`if` expression (added 2026-10-31)**: `if c { a } else { b }` is a value only in the positions that take one value: `let` / `var` initializer, plain `=`, `return`, and a `= expr` function body (like Swift's SE-0380). Grammar: `value_expr : expr | if_expr` replaces `expr` in just those rules of `koala.y`, so `if` never starts a sub-expression and bison has no new conflicts; `if_branch` is `{ value_expr }` (an optional `;` before `}` because a newline inserts one), and `else if_expr` gives `else if`, which builds the same AST as `else { if ... }`. Missing `else` and `x += if ...` are reported by the grammar. AST: `IfExpr { cond, then_exp, else_exp }` (`EXPR_IF_KIND`). `parse_if_expr()` requires a `bool` condition and passes `expected` (from a typed decl, `return`, or the function body via `parse_single_expr_stmt()`) to both branches; without it the result type is the common one (`T` + `nil` → `T?`, `T` + `T?` → `T?`, class → trait). `emit_ir_if_expr()` adds no op: a mutable result local `%if`, `branch` to `if-expr-then` / `if-expr-else`, each branch converts (`_build_obj_intf_upcast()`) and moves into `%if`, then both jump to `if-expr-end`; SSA makes the phi. No `if let` and no narrowing inside the branches yet (TODO §36).
- **let-else, early-exit unwrapping (replaces `guard`, decided 2026-10-27)**: `let v = expr else { ... }` runs the else block when `expr` is nil; otherwise `v` has type `T` in the enclosing scope from the next statement on. It is a pure syntactic desugaring: `let_else_stmts()` in `koala.y` emits two **sibling** statements, `let v = expr` and `if v == nil { ... }` (`IfStmt.is_let_else = 1`), reusing the early-return narrowing above, with no new symbol kind and no new IR. `parse_if()` runs two independent checks on it: `expr` must be optional (checked before the generated `==` is visited, so the error never points at a comparison the user didn't write); and the else block must exit (return / break / continue / `panic()`), otherwise it reports an error and then treats the block as exiting, to avoid cascading errors. Single-value `let` only: no `var`, and no bare `else return x` form. **Tuple form (added 2026-10-30)**: `let (a, b) = expr else { ... }` and `var (a, b) = ...` are `tuple_decl` rules, not a desugaring: `TupleDeclStmt.else_block` holds the block. `parse_tuple_decl()` checks that `expr` is optional, parses the block (before the names are added, so it cannot see them) and requires it to exit, then destructures `expr`'s source tuple type with the usual checks. `emit_ir_tuple_decl()` branches on `expr != nil` to a `let-else` block and a `let-ok` block, moves the value into a non-optional tuple local and unpacks it with `build_unpack_vars()`; no hidden variable is introduced.
- **可选链 `?.`**：`f.foo()?.get_id()`——接收者为 nil 时整个链短路为 nil，不 panic。**Disabled for now (2026-10-31)**: `?.` type-checks, but irgen cannot emit it (a method call aborts in `update_call_args`), so `parse_dot()` reports "'?.' is not supported yet, use 'if let' or '!.'." The grammar rule, `DOT_OPTIONAL` and its type inference are kept for a later implementation (TODO §33 item 9).
- **强制解包 `!`（后缀）**：`v!` 断言 `T?` 非 nil 并取值，IR 下降为 `nil_check`（opcode `OP_NIL_CHECK`，`FORMAT_RxRx`）；对 nil **触发运行时异常**（消息 ``forced unwrap (`!`) of a nil value``）——本轮 `fix unwrap(!) bug` 修复了此前对 nil 静默返回 `none` 的行为。作用于非可选值时仅告警并原样透传。是“我确知非 nil”的逃生口，不替代窄化，也**不是错误处理通道**——可失败转换用 `_or` / `try_`（见 §6）。
- **展开 `!`（后缀，变参位）**：`f(l!)` 把 list `l` 的元素展开为变参实参（与强制解包同形不同义，按上下文区分）。
- **无 box/unbox**：实现层不存在装箱机制——值类型进入普适 `any` / 泛型容器无需变身。对照：Java autoboxing（隐藏分配 + Integer 缓存陷阱）、C# struct 装箱、Kotlin Int-as-Any 装箱、Go interface{} 装箱。"普适 any + 泛型"与"零装箱"通常互斥，Koala 两者兼得，是 VM / 表示层的工程成就。
- 零装箱同时是"无隐藏特性"原则的直接推论（装箱即隐藏分配、隐藏身份变化），也是基准性能的贡献项。

### 2.6 枚举 `enum`（设计目标：class 单例；当前实现：int64，见下方「已实现部分」）

> **已实现部分（2026-11-27）**：当前实现走的是**编译期 `TYPE_ENUM`、运行时 int64**（下表「放弃的方案」第一行），
> 而不是下面的 class 单例模型。据此已落地的规则：
>
> - enum **不能**声明 bases（`enum E : Printable {}` 是语法错误），也没有自定义方法。
> - 编译器给每个 enum 固定加上 `Printable`、`Hashable`、`Equatable[E]`（与 class 自动根 trait 一致，
>   **故意没有 `Comparable`**），所以 `[T : Equatable]` 泛型约束、`dict[E, V]`、trait 变量都可用；
>   `c.hash()` / `c.fmt(f)` 复用 int64 的实现，`c.name()` 返回成员名。
> - 这三个 trait 直接取自 `std/builtin`，用户同名的 trait 遮不住它们（class 会被遮住）。
> - 不写进 `.klc`：enum 导入时由 `load_enums()` 重新生成，klc 格式与 VM 不变，旧 klc 仍可用。
> - 打印 enum 输出**整数**（运行时是 int64），要名字显式调 `c.name()`。
> - 已知漏洞：`let x Comparable[int] = C.RED` 仍能通过（int64 回退导致），见 `issues/issue-134.md`。

**定位**：enum 是一组固定的、具名的常量，成员**不带数据**。成员要带数据时用 `sealed trait` + class
（`Koala_TODO.md` §55）。两者只共用一处逻辑：`switch` 判断成员集合是否封闭。

**模型：final class 的语法糖，成员是全局复用的单例。**

```kl
pub enum Color { RED, GREEN, BLUE = 10, ALPHA }
```

编译器生成（伪代码）：

```kl
pub class Color : Equatable[Color] {
    pub let value int64
    let name str

    // 私有：外部不能构造
    func __init__(v int64, n str) {
        value = v
        name = n
    }

    pub func fmt(f Formatter) { f.write_str(name) }

    pub static let RED   = Color(0, "RED")
    pub static let GREEN = Color(1, "GREEN")
    pub static let BLUE  = Color(10, "BLUE")
    pub static let ALPHA = Color(11, "ALPHA")
}
```

**单例复用**：每个成员在整个程序里只创建一次，`Color.RED` 只是读取，不会 new 对象。

- 创建：在模块 `__init__` 的最开头执行，早于所有用户全局变量的初始化，所以 `let g = Color.RED`
  不管写在 enum 前还是后都能读到。
- 读取：每次 `Color.RED` 都读同一个对象，`a = Color.RED; b = Color.RED` 后 `a` 和 `b` 是同一个对象。
- 跨包：被导入的模块总是先初始化完（`resolve_import` 先于本模块的 `__init__`）；`pkg.Color.RED` 走
  现有的 `IMPORT_KIND_GLOBAL`，导入方拿到的是导出方的同一个对象。
- 不会出现第二个对象：构造函数私有，`Color(...)` 报错；成员不能赋值，`Color.RED = ...` 报错；
  `Color.from(v)` 返回已有的单例，不 new。

**`static let`**：类级的只读成员，enum 的成员就是它，普通 class 也可以用。

- 语言层面：符号在类的符号表里，`Color.RED` 由 `parse_dot` 按“类名.成员”解析，和 `Date.from_str`
  走同一条路径；模块的符号表里没有它。
- 运行时：值放在现有的全局槽位里，内部名为 `Color.RED`（带 `.`，用户写不出来，不会和用户的变量
  重名），读取用现有的 `get_global`。不改 VM、指令和 klc 格式。
- `static` 目前只能修饰 `func`（`koala.y` 的 `STATIC func_decl`），`static let` 要新增语法。

**规则**

```kl
let c = Color.BLUE
print(c)                    // BLUE
print(c.value)              // 10
print(c == Color.BLUE)      // true

let a = Color.from(11)      // Color?，ALPHA
let b = Color.from(7)       // nil

let e Color = 10            // 错误：不能隐式转换
let i int = c               // 错误：要写 c.value
let gt = c > Color.RED      // 错误：要写 c.value > Color.RED.value
Color(0, "RED")             // 错误：不能构造
Color.RED = Color.BLUE      // 错误：成员不能赋值
```

- 没有隐式转换：与“去掉数值的隐式提升”（§5）方向一致，int 和 enum 互转都要显式写。
- 不能比较大小：Python 的 `Enum` 默认也不能；而且按值比较和按声明顺序比较会得到不同结果
  （`enum E { A = 10, B = 1 }`，按值 `A > B`，按顺序 `A < B`）。以后要加不会破坏已有代码，
  加了就很难再去掉。
- 只能写在顶层，可加 `pub`；成员名只能用大写字母、数字和 `_`，以字母开头；值必须是整数字面量，
  且在 int64 范围内；不写值时自动递增；成员名和值都不能重复。
- enum 是普通 class，所以 `list[Color]`、`dict[Color, int]`、`Color?`、转 `any`、泛型 `T`、
  自动契约（§2.2）都按 class 的规则工作，不需要单独的类型种类。

**放弃的方案**

| 方案 | 做法 | 放弃原因 |
|---|---|---|
| 运行时 int64（分支 `new_enum`） | 新增 `TYPE_ENUM`，成员折叠成 int64 常量 | 每个处理类型的地方都要加 `TYPE_ENUM`；跨包、泛型、打印、方法都要另做；转成 `any` 后丢失枚举身份 |
| 编译期 class、运行时 int64 | 类型检查当 class，值是 int64，不分配对象 | 值在运行时不认识枚举，打印、`any`、`is` 都有问题；禁止转成 trait 又会挡住大量常见用法 |
| 隐藏的模块级全局变量 | 每个成员是一个编译器生成的模块变量 | 成员应属于类，不属于模块；改为 `static let`，只借用全局槽位做存储 |

**范围**

- 第一版：`static let`、enum 语法和成员校验、脱糖、`fmt`、`value`、容器和泛型、跨包。
- 之后：`Color.from(v)`（普通的 `pub static func`）、`c.name()`、`switch` 的语义（必须穷尽，否则要有
  `_` 分支）。
- 以后再定：遍历所有成员、枚举内自定义方法、大小比较、在函数或类内声明、`switch` 作为表达式、
  位标志枚举。

**待确认**：循环导入时 `_find_module` 会返回还没初始化完的模块，可能读到空的槽位；默认参数
`func f(c Color = Color.RED)` 现在要求字面量或常量，是否支持要单独决定。

---

## 3. 运算符模型：钩子与契约分轨

### 3.1 Magic 服务语法、普通方法服务 API

**总哲学：Magic method 服务于“语言语法”，不服务于“普通 API”。** 这一句既是 magic 函数的哲学，也是 top-level 函数的哲学——它把“带特殊能力的方法”切成三类互不重叠的机制。这是理解 §3.2 运算符禁令的前提。

**① Magic 函数 `__xxx__()`：只由语言语法直接触发的协议钩子。**

```
语言语法  →  编译器识别  →  __xxx__()
```

magic 只能由语言语法经编译器下降触发，**用户不能通过 dot 访问**（`obj.__xxx__()` 非法，编译器直接阻止）。magic 的全集就是**语法钩子**：43 个运算符钩子（`+ - * /`、`== != <`、`x[i]`、`x[a:b]`、`x in seq`、`obj(...)`、`Type(...)` 等，详见 §3.2）、`__str__`（字符串转换，由 `str(x)` 构造触发）、`__init__`（构造，由 `Type(...)` 触发）。

`__xxx__` 只存在于语言协议层，**普通用户 API 永远不需要通过 magic 函数暴露**。既然编译器已在语言层面干掉了 magic 的 dot 访问，就**无需再依赖文档约定来防止误用——语言本身即封闭**；这也根除了旧隐患：`@intrinsic` 空 body 被显式 dot 调用时静默返回 none，如今这条路径根本不存在。

> **`len` / `hash` 不是 magic，也没有对应 dunder**：长度、哈希不是任何语法的直接钩子（hash 只是 `d[x]` 下标内部间接用到的一步），它们就是普通方法 `x.len()` / `x.hash()`。

**② 普通方法：对象 API，dot 可达、可链式。**

```kl
obj.foo()
obj.foo().bar()
obj.len()        // 长度
obj.hash()       // 哈希
obj.iter()       // 迭代入口
obj.has_next()
obj.next()
```

迭代（`iter` / `has_next` / `next`）与长度、哈希（`len` / `hash`）一律是普通方法，dot 可达。

**③ top-level 函数：只放“真·普通函数”，不放映射别名。**

top-level 函数必须有**独立函数体**——包括 `@native`（C 实现）函数：**`@native` 只是“普通函数用 C 写”，不是 magic**。保留判据见 §8.8（逐项裁“独立价值”）：`abs` / `format` / `min` / `max` / `pow` / `print` / `typeof` 等。

**取消 top-level → 方法的 @intrinsic 映射**（`len(x)`、`hash(x)`、`iter(x)`、`reversed(x)`）。根因：Python 是动态语言，`len(x)` 是运行期鸭子分派（`type(x).__len__`）的全局入口，别无选择；**Koala 是静态语言**，`x.len()` 编译期即按静态类型 / trait bound 解析并类型检查，再放一个 top-level 别名只是多一层隐藏改写、零收益（违背 nothing hidden / simplicity）。故 len / hash / iter / reversed 一律走方法，**无 top-level 形态**；`next` 同理只是 `Iterator.next()` 方法，无 top-level `next`。

**Update (2026-10-31)**: `len(x)` (already an `@intrinsic` in `__builtin__.kl`) and `hash(x)` exist as top-level intrinsics after all. `hash(x)` lowers to the new `OP_HASH`, which calls the hash slot of the value's own runtime type, so it works on any value, including a value of a type parameter (an interface value keeps its object's type). For the same reason a type parameter gets `==` / `!=` and `t.hash()` from the automatic `Equatable` / `Hashable` even when its bound does not declare them: `get_func_from_tp()` looks in the bound first, then in these two traits; `==` / `!=` lower to a plain compare (`OP_NUM_EQ` → `kl_call_eq`), `t.hash()` to `OP_HASH`. `iter` / `reversed` / `next` stay methods only. The automatic `Printable` is handled the same way: `t.fmt(f)` on a type parameter lowers to the new `OP_FMT`, which calls the fmt slot of the value's own type.

> **`str(x)` 不是 top-level 函数**：`str` 是 **class**，Koala 没有 `new`，`str(x)` 就是 str 类的**构造函数**（new 一个字符串对象），转换经 `__str__`；归 §8.8 ⑦（类 / 构造器）。

**三类机制方向对照：**

```
Magic:      语言语法 → 编译器 → __xxx__()      （dot 封闭；仅语法钩子）
普通方法:    obj.method()                      （dot 可达、可链式；对象 API）
top-level:  真·普通函数（含 @native C 实现）   （独立函数体；非映射、非 magic）
```

**边界因此非常清楚**：magic 是协议层唯一入口、只由语法触发、dot 封闭（全集 = 43 运算符钩子 + `__str__` + `__init__`）；普通方法是对象 API、dot 可达（len / hash / iter / has_next / next 都在此列）；top-level 只放有独立价值的真函数，**不存在“top-level 映射到方法”这一层**。

### 3.2 运算符钩子族与契约分轨

Koala 的运算符重载由 **dunder 本身授予（语法钩子），而不是由 trait 声明授予**——实现了 `__add__`，`p + p2` 天然可用，无需任何声明仪式。Koala 存在运算符相关 trait（`Arithmetic` / `Bitwise`，见下文），但它们只是**泛型约束标签，不参与运算符能力的授予**。四条钩子族：

1. **算术 / 位运算符**
2. **下标访问**：`__getitem__` / `__setitem__` / `__getslice__` / `__setslice__`
3. **可调用**：`__call__`（不设 Callable trait——`__call__` 的入参个数不固定，而 Koala 无变参泛型，任何 trait 形状都无法表达“任意参数可调用”，故只留钩子、不设契约）
4. **比较运算符**：全部六个 `__eq__` / `__ne__` / `__lt__` / `__le__` / `__gt__` / `__ge__`

要点：

- 每个类型**自行定义**运算符参数类型，无跨类型签名强制。
- **运算符契约拆成两个 trait**（定义于 `number.kl`），同为**泛型而存在**——`func f[T : Arithmetic]` 凭它约束运算符能力；class 必须声明 `: Arithmetic` 才满足这个约束，只实现 dunder 不算（见 §3 的泛型约束规则）：
  - **Arithmetic[T]**：五件二元算术（`__add__` / `__sub__` / `__mul__` / `__div__` / `__mod__`）+ 一元 `__neg__`；
  - **Bitwise[T]**：五件二元位运算（`__shl__` / `__shr__` / `__bitand__` / `__bitor__` / `__bitxor__`）+ 一元 `__bitnot__`。

  内建遵循：int64 / uint64 两者全遵循（uint64 不声明 `__neg__`——无符号取负无语义，靠部分 trait 实现机制自动 not_impl 占位）；float64 只遵循 Arithmetic（含 `__neg__`）。两个存在理由：其一，让泛型有能力实现运算符；其二，性能——用户类型的二元运算符经 `OP_NUM_*` 协议指令分发，**不创建 call frame**（内建数值走专用指令，同样零帧；只有普通方法调用付帧）。一元协议 op 尚未落地（现 `OP_UNARY_*` 为 IR 层伪指令），泛型一元分发列入后续施工。比较运算符不入这两个 trait，归 Equatable / Comparable 契约轨。

  泛型例子：

  ```kl
  func add_pair[T : Arithmetic](a T, b T) T {
      return a + b
  }

  print(add_pair(3, 4))    // T 推断为 int64
  ```

  函数体内 `a + b` 的操作数类型是未知类型 T，编译器不知道具体实现，但因 `T : Arithmetic` 约束而知道"加法可用"：IR 下降为协议 `add` 指令，后端转为 `num.add`（字节码 `OP_NUM_ADD`，数值协议指令），目标运行时经 Arithmetic intf-table O(1) 分发到 T 的 `__add__`，全程不创建 call frame。当前实现状态（2026-08 实测）：**十六件二元运算符的 IR 下降链路已全部打通**——IR 协议指令（`add/sub/mul/div/mod`、`shl/shr/and/or/xor`、`cmplt/cmple/cmpgt/cmpge/cmpeq/cmpne`）经优化器后保留，isel `num_ops_rules[]` 十六条 `OP_BINARY_* → OP_NUM_*` 映射齐备，寄存器分配后存活到 LIR；**比较族六件与算术族五件 VM handler 均已落地，`test_generic_9` 转绿**。尚不支持：泛型一元 `-` / `~`、泛型复合赋值（`+=` 等）、VM 侧位运算 `OP_NUM_*` handler 族（5 件）——详见 `docs/Koala_TODO.md`。

  **trait 作参数类型（如 `a Arithmetic[int]`，对标 Rust `dyn Trait`）时运算符语法不可用——设计边界，非实现缺口**：trait 运算符方法实例化后是实现侧的具体签名（如 `__add__(int64) int64`），而操作数是 trait 值本身，类型不匹配即编译报错；trait 值与具体类型混算（如 `a + 100`）同样报错。Rust 同理：运算符 trait 族（`std::ops::Add` 等）`add(self, ...)` 按值消费 self，非 dyn-compatible，`dyn Add` 根本写不出来。运算符只存在于具体类型与泛型（`T : Arithmetic`）两条路径；trait 值上的协议能力（长度、哈希等）经普通方法访问（`tv.len()` / `tv.hash()` 等），magic dunder 的 dot 调用一律封闭（§3.1）。
- **语义 trait 保留 dunder 声明**（如 Sequence 声明 `__getitem__` 等）：它们定义概念并只约束遵循者，对标 Python collections.abc。
- **Comparable 保持现状**：`Comparable[T] : Equatable[T]`，声明四个排序方法加继承的 `__eq__` / `__ne__`（曾考虑的单 `cmp` 方案随"合并进 any"动机消失而作废）。
- **运算符只走语法糖，禁止显式函数调用**（学 Swift）：运算符钩子的唯一入口是对应语法，按名字显式调用是编译错误，报错信息直接指向应使用的语法糖。禁止范围（43 个）：
  - 算术与复合赋值：`__add__` / `__sub__` / `__mul__` / `__div__` / `__mod__` / `__neg__`、`__iadd__` / `__isub__` / `__imul__` / `__idiv__` / `__imod__`（走 `+ - * / %` 及 `+= -= *= /= %=`）；
  - 位运算与复合赋值：`__bitand__` / `__bitor__` / `__bitxor__` / `__bitnot__` / `__shl__` / `__shr__`、`__ibitand__` / `__ibitor__` / `__ibitxor__` / `__ishl__` / `__ishr__`（走 `& | ^ ~ << >>` 及对应复合赋值）；
  - 逻辑：`__and__` / `__or__` / `__not__`（走 `&& || !`）；
  - 比较：全部六个（走 `== != < <= > >=`）；
  - 下标：`__getitem__` / `__setitem__` / `__getslice__` / `__setslice__` / `__getsub__` / `__setsub__`（走 `x[i]`、`x[a:b]`、`x[key]`）；
  - 可调用：`__call__`（走 `obj(...)`）；成员判定：`__contains__`（走 `x in seq`，`in` 表达式已有语法、语义下降待实现）；构造：`__init__`（走 `Type(...)`，二次显式构造属于隐患，一并禁止）。

  **这 43 个运算符钩子只是“magic 一律 dot 封闭”这条普遍规则（§3.1）中最大的一族，不是特例**：所有 magic dunder——运算符钩子加 `__str__` / `__init__` 等协议入口——都不接受 `obj.__xxx__()` 显式 dot 调用。能力并不因此丢失，只是改走两个合法入口：**语言语法**（运算符、`x[i]`、`x[a:b]`、`x in seq`、`obj(...)`、`Type(...)`、`str(x)` 构造）与**普通方法**（`x.len()` / `x.hash()` / `x.iter()` / `x.next()` 等——len / hash 与迭代协议 `iter` / `has_next` / `next` 本就是普通方法、非 dunder，天然 dot 可达）。动机同 §3.1：显式 dot 调用 magic 不提供超出语法糖的任何能力，反而曾是静默错误入口——`@intrinsic` 空 body 被显式调用静默返回 none，语言层封闭后此路径不复存在。禁止不影响泛型分发：`max[T: Comparable]` 之类的运算符分发走编译器在运算符 call site 生成的 intf-table，不经用户显式调用路径。

  **禁令对接收者形态无差别**：具体类型、trait 值（如 `Arithmetic[int]`）、泛型类型参数（`T : Arithmetic`）三种形态的显式 dunder 调用报同一条禁令错误。泛型参数的成员解析经 bound 完成——bound 是 T 的成员唯一事实源，运算符下降与点号成员访问共用同一条 bound 查找；正因 bound 承诺了方法存在，T 上的显式调用报的是“禁止”而非“方法不存在”，拒绝理由是规则而不是能力缺失。禁令覆盖**全部** magic dunder，不因接收者形态或协议类别而豁免：`T : Equatable` 的 `__eq__`、`T : Arithmetic` 的 `__add__` 经 bound 解析后，运算符下降照常，但同样不接受 `x.__eq__()` / `x.__add__()` 显式 dot 调用。（`len` / `hash` 是普通方法、非 magic，`x.len()` / `x.hash()` 直接 dot 可达，不在禁令之列。）

  **禁令按符号划界，不按名字形状**：直接调用禁令的适用对象是特定符号族——内置运算符钩子（上述 43 个）、内置协议 magic dunder（`__str__` 字符串转换、`__init__` 构造——禁止的是 `obj.__xxx__()` 这条 dot 路径；字符串化走 `str(x)` 构造器、构造走 `Type(...)` 语法）、编译器自动生成的符号（`@specialized` 生成物，见 §7.4）。dunder 名字形状本身不构成禁令依据：**用户自写的 `__foo__` 是合法声明、普通可调用的符号，不做任何拒绝**。

---

## 4. Trait 与分发机制

- **intf-table**：Rust 风格的每类 trait 表，**O(1) 接口分发、无需查找**——槽位含方法名 + code_index，trait 调用 = 槽位一次间接调用；class 方法调用 = 编译器查参后的**直接调用，零开销**。
- **trait 值表示（intf 值）**：具体类型扩宽为 trait 类型的值（如 `let e Equatable[bool] = false`），TValue 首字携带该类的 intf-table 指针，载荷原样保留。**扩宽是单向的**：primitive（int/float/bool 等）cast 到 trait 后原 tag 即告丢失，不可 downcast 回具体类型（对照：`any` 通道保留 tag，支持 `isinstance` 窄化）。每个 intf-table 带一个回指实现类 TypeObject 的指针，供运行时自描述（`typeof` / `print` / GC 标记）——这是运行时内省设施，不是面向用户的 downcast 通道。
- **部分 trait 实现**：class 遵循 trait 时允许只实现其中一部分方法。未实现的方法在 intf-table 中填入 `not_impl` 占位对象，加载期仅警告、不阻断；只有当未实现的方法被真实调用时抛异常 `Exception("function xxx in xxx is not implemented.")`——语义是"这需要你去实现它"。这一设计直接消灭了 Java 的适配器类生态：Java 强制接口全量实现，迫使生态发明 MouseAdapter / WindowAdapter 之类的空壳抽象类，只为让用户覆写十个方法中的一个；Koala 的答案是声明归声明、实现按需，intf-table 保持 O(1) 静态分发——**契约在类型层面完整，义务在实现层面宽容**。
- **泛型约束**：如 `T : Comparable[T]`。**Rule, with no exceptions (2026-11-07):**
  - A type parameter can only use what its bound provides: calling a method on a `T` or applying an operator to it needs a bound that declares it.
  - A type argument satisfies a bound only by having that trait: declared in its base list, or added automatically. Having the methods is not enough. This also applies to inferred type arguments.
  - The automatic traits count as having the bound: every class has `Equatable`, `Hashable` and `Printable`, so `[T]` already can use `==`, `!=`, `hash()` and `fmt()`, and `T : Printable` is satisfied without declaring it.
  - A concrete type is not a type parameter: `a < b` on two `Score` values only needs `__lt__`, and `Score` still does not satisfy `T : Comparable` unless it declares it.
- **One list of type arguments:** a class implements a generic trait once. `class C : G[int] & G[str]`
  is a compile error, also through another trait, because the intf-table has one entry for `G`. The
  same arguments reached twice, as in a diamond, are one trait.
- **自类型推断**：裸遵循自动推断自类型参数（如 Equatable → Equatable[bool]），无 Self 关键字。
- **LRO（线性化）**：`--dump=itable` 可见每个类的 Intf-Table——槽位含方法名 + code_index + parents。线性化顺序：`[0] any` 打头，紧接编译器自动遵循的三契约 `[1] Printable / [2] Hashable / [3] Equatable`（§2.2），之后才是用户声明的 trait（按 C3 线性化，菱形继承去重，test-run/test_lro.kl・test_lro_2.kl 守护）。类型内省可见全部遵循关系与编译器插入的内容，无隐藏。
- **变型**：参数与返回值一律**不变**（invariant），不支持协变 / 逆变。根因：泛型场景下协变返回值无法适配——intf-table 槽里存的是实现类的具体方法，返回值原样拷贝，没有 concrete→trait 的适配层（上述三轨分发不含“返回类型改写”一轨），协变返回在泛型分发下无法静态保证类型一致，故一律收为不变。落地要求：实现侧必须按 trait 声明的原类型收发——`iter()` 声明 `Iterator[T]` 就只能返回 `Iterator[T]`（不能返回 `StrIter`），`Map.keys()` 声明 `Sequence[K]` 就只能返回 `Sequence[K]`（不能返回 `list[K]`），`Set.union()` 声明 `Set[T]` 就只能返回 `Set[T]`（不能返回 `hashset[T]`）；具体实现仍可在函数体内构造具体类，由返回下降完成 make_intf 上转。“宽进”不靠覆写期变型，而靠 trait 设计期选最小能力类型（如参数一律 `Iterable[T]`）。
  - **The compiler checks this (2026-11-07):** `check_intf_methods` runs after `build_intf_table` and before IR generation. For each method a trait declares and a class implements, with `T` bound, the number of parameters, each parameter type and the return type must match exactly. `T?` -> `T`, `any` -> `int`, `Set[T]` -> `hashset[T]` and `int` -> `int8` are errors. Parameter names and default values are not compared, and a method with a type parameter of its own is not checked.
  - **A union parameter of the class** is valid when it takes everything the trait's parameter declares: `bytes.__contains__(value uint8 | bytes)` matches `item uint8`.
- **泛型实参不变（2026-11-10）**：两个泛型类型相等，当且仅当每一层的类型实参都相等。`list[Dog]` 不是 `list[Animal]`，也不是 `Iterable[Animal]`；`Foo[Dog]` 不是 `Foo[Animal]`；`list[int]` 不是 `list[any]` / `list[int?]`；tuple 同理。只读 trait（`Iterable`）也不开协变，没有 `out` / `in` 声明。与 Go、Rust 一致。两条根因：
  - **类型安全**：可变容器若协变，经另一个名字就能写入别的实现类（Java 数组的 `ArrayStoreException`）。
  - **表示不同、不藏开销**：intf 值首字带实现类的 intf-table，`list[Animal]` 与 `list[Dog]` 的元素表示不同，二者之间不存在零开销视图；转换只能逐元素复制，一次赋值暗做 O(n) 复制违背 nothing hidden。需要时由用户显式新建容器、逐个 `append`。
- **只转换值，不转换类型**：make_intf 只发生在“一个值被放进静态类型为 trait 的槽位”的时刻，与它在第几层无关；包裹它的容器、泛型实例从不整体转换。槽位包括：赋值、传参、`return`、字段赋值、**新建 list / dict 字面量的元素**、**泛型类构造函数中类型为 `T` 的参数**（`T` 被实例化为 trait 时）。新建的东西（字面量、构造调用）类型一开始就是目标类型，不是从别的类型转换过去，因此不违背不变性：

  | 写法 | 结果 | 原因 |
  |---|---|---|
  | `let xs list[Animal] = [Dog()]` | ✅ | 新字面量，元素在放入时转换 |
  | `let g list[list[Animal]] = [[Dog()]]` | ✅ | 每一层都是新字面量 |
  | `Foo[Animal](Dog())` | ✅ | 实参放进 `T = Animal` 的槽位 |
  | `[Foo[Animal](Dog())]` 作为 `list[Foo[Animal]]` | ✅ | 元素类型正好是 `Foo[Animal]` |
  | `[dogs]`（`dogs` 是已有的 `list[Dog]`）作为 `list[list[Animal]]` | ❌ | 已有容器不转换 |
  | `[Foo[Dog](Dog())]` 作为 `list[Foo[Animal]]` | ❌ | `Foo[Dog]` ≠ `Foo[Animal]` |
  | `let t (Animal, int) = (Dog(), 1)` | ❌ | tuple 字面量不取期望类型 |

  实现：字面量元素在 `irgen.c` 的 `emit_ir_list()` / `emit_ir_map()` 经 `literal_item()` 按容器的类型实参转换；构造函数实参由 `try_to_build_type_arg_cast()` 按实例的类型实参转换（无约束的 `T`；有约束的 `T` 仍由 `try_to_build_tp_args_cast()` 转成约束的 intf 值）。测试：`test-run/test_literal_trait_elem.kl`、`test-run/test_generic_ctor_trait_arg.kl`、`test-kl/test_generic_invariant.kl`。
- **类型实参推断只看实参，不看期望类型**：`let f Foo[Animal] = Foo(Dog())` 推断为 `Foo[Dog]` 后报错，需写 `Foo[Animal](Dog())`；返回 `list[T]` 的泛型函数同理。同一个 `T` 的各实参类型必须完全相同，不求公共类型：`pick(1, 2.5)`、`pick(Dog(), Cat())` 报错，写 `pick[Animal](...)`。与 Go、C# 一致（Java / Kotlin / Swift / Rust 会把期望类型传进构造调用参与推断，Koala 暂不做）。
- **一个类型参数至多一个约束**：`T : A & B` 报错 "can only have one bound"；需要多种能力时，声明一个继承它们的 trait 作为约束。

**三轨分发，零运行期名字解析**——Koala 全部调用形态归入三条轨道，没有一轨需要 vtable 式的方法名运行时查找：

| 调用场景 | 分发机制 | 查表开销 |
|---------|---------|---------|
| class 自身方法 | 同模块编译期解析为直接调用（CALL rel32）；跨模块按名查 `tp->members`（wasm import 风格，绑定期完成） | 零（直调）／绑定期一次 |
| trait 泛型分发 | `itables[idx]`（intf-table 按编译期定死的下标） | 一次索引 |
| 协议 dunder（运算符/哈希/下标等） | `slots[id]`（`SlotId` 编译期定死，见 §7.3） | 一次索引 |

`TypeObject` 上因此只有两张分发表：`itables` 与 `slots[]`（热区分发数据，紧邻排布）——不存在也不需要 vtable；方法名字典（`members`）只服务跨模块绑定与内省，不在调用热路径上。

---

## 5. 数值类型

- 类型族：`int`（机器字）、`int8/16/32/64`、`uint8/16/32/64`、`float16/32/64`。
- **The class declarations in `libs/std/builtin/number.kl` are the promotion rule (2026-11-07).**
  The compiler has no promotion step for binary operators: an operator is a method of the left
  operand, the right operand must be compatible with its parameter, and the result has its declared
  return type (§5.3).

  | Left operand | Declared base | Comparison parameter | Arithmetic parameter and result |
  |---|---|---|---|
  | `int8/16/32`, `uint8/16/32` | `Comparable[int64]` | `int64` | `int64` |
  | `int64` | `Comparable & Arithmetic & Bitwise` | `int64` | `int64` |
  | `uint64` | `Comparable & Arithmetic & Bitwise` | `uint64` | `uint64` |
  | `float16/32`, `bfloat16` | `Comparable[float64]` | `float64` | `float64` |
  | `float64` | `Comparable & Arithmetic` | `float64` | `float64` |

  - **Narrow integers and literals work with `int64`, signed or not.** `int8 + int16`,
    `uint8 + uint8`, `uint8 + int8` and `uint8 + 1` are all `int64`, so `uint8(1) - uint8(2) == -1`.
    A narrow operation does not wrap at its own width: `INT8_MAX + INT8_MAX == 254`. Only `int64`
    wraps: `INT64_MAX + 1 == INT64_MIN`.
  - **`int64` and `uint64` cannot mix.** `uint64` is the one integer type that does not fit into
    `int64`: an explicit conversion picks the domain, `int64(m) + n` or `m + uint64(n)`.
  - **`uint64` on the left accepts unsigned narrow values and literals.** `uint64 + uint8` is
    `uint64` because `uint8` widens to `rhs uint64`, while `uint8 + uint64` is an error because
    `uint64` does not fit `rhs int64`: the left operand decides. `uint64 - uint64` wraps at
    `UINT64_MAX`: `uint64(10) - uint64(20) == 18446744073709551606`.
  - **The result never narrows implicitly.** `a += 1` with `a int8` and `let c int8 = a + b` are
    errors, because the `int64` result cannot go back to `int8` without `int8(...)`.
  - **Comparisons follow the declared parameter.** Both operands are converted to it, so
    `uint8(1) < int8(-1)` is false.
  - **Unary operators follow the declarations too** (`Koala_TODO.md` §75). Narrow integers declare
    `__neg__() int64` and `__bitnot__() int64`; `float16/32` and `bfloat16` declare
    `__neg__() float64`; `uint64` declares only `__bitnot__() uint64`, so `-x` on a `uint64` is a
    compile error. `~uint8(5)` is `-6` of type `int64`, `~uint64(5)` is `18446744073709551610`.
- **隐式转换（赋值 / 返回 / 传参）的允许方向**：有符号 → 更宽有符号；无符号 → 更宽无符号；无符号 → 值域能容纳它的更宽有符号（uint8→int16/int32/int64、uint16→int32/int64、uint32→int64）。反之一律需要显式 cast：**有符号 → 无符号**（含同宽度，如 int8→uint8、int64→uint64）、**窄化**（int16→int8、uint32→uint16）、**uint64 → int64**。显式窄化在变量路径上按 §5.1 的 wrap 语义保留低位再重解释。
- **A widened value keeps its own type at run time.** Passing a narrow value to a wider parameter
  inserts no conversion, and the VM handles a narrow tag wherever a wider one is expected: after
  `l.append(int8(1))` on a `list[int64]`, `typeof(l[0])` is `int8`, while `l[0] + 1`, `1 in l` and a
  dict key lookup all work by value. On a declared number type `is` follows the declared type; on
  `any` it sees the type at run time.
- **Generics and number types.** Compatibility in a generic bound applies only to number types:
  `int8` declares `Comparable[int64]` and can be passed as an `int64`, so it satisfies
  `T : Comparable` with `T` bound to `int8`. Other types stay invariant (§4). A type argument is not
  widened: `ut.assert_int_eq(a int, b int)` and `ut.assert_uint_eq(a uint, b uint)` take concrete
  types and accept narrow arguments, while both arguments of `ut.assert_eq[T]` must agree on `T`.
- **Tests**: `test-ut/test_int8.kl`, `test_uint8.kl`, `test_int16.kl`, `test_uint16.kl`,
  `test_int32.kl`, `test_uint32.kl`, `test_int64.kl` and `test_uint64.kl` cover each width.
  `test-run/test_number.kl`, `test-run/test_number_narrow_values.kl` and
  `test-kl/test_number_errors.kl` cover the rules above.

### 5.1 数值类型转换：常量与变量分轨

同一段 `dst(src)` 写法，走两条完全不同的路径——**常量在编译期判定合法性，变量在运行期按开关选择策略**。

- **常量转换：编译器无条件校验，不受 `--int-trap` / `--float-trap` 影响。** 折叠期对每个常量 cast 做数学合法性检查，越界、截断小数、精度丢失一律 `klr_error` 直接编译失败。常量值在编译期已完全已知，不存在"运行时才发现"的余地，因此这条路径上 trap / wrap 的二选一没有意义——不合法就是不合法。
  - `float16(32767)` → `constant float overflow in cast: cannot cast from int16 to float16`（折成 32768，往返校验不一致）；`int8(300)`、`uint8(-1)`、`int64(1.5)` 同理。
  - 判定用**往返一致性**而非单纯区间比较，所以纯精度丢失也被拒绝：`float32(2147483647)`、`float64(9007199254740993)` 都报错。
  - 实现：`check_int_const_cast_valid` / `check_uint_const_cast_valid` / `check_float_const_cast_valid`（`src/klr/opt/const_copy_prop.c`），由 const-copy-prop pass 调用，不读任何 cast 开关。`koala` 默认经 `--cgen` 打开该 pass；`koalac` 需 `--opt`（或 `--isel` / `--lsra` / `--cgen`）。
- **变量转换：降级为 op，由标志位控制。** 非常量 cast 在 `isel_lower_cast` 中选四个操作码之一——`OP_INT_CAST` / `OP_FLOAT_CAST` / `OP_FLOAT_TO_INT` / `OP_INT_TO_FLOAT`——目标类型与模式一起编码进 `cast_flag`，由 `include/runtime/do_cast.h` 在 VM 中执行。`int_cast_mode()` / `float_cast_mode()`（`include/parser/cmd.h`）是全项目唯一读取这两个开关的地方，只被 isel 使用。
  - **开关打开 → mode 0（trap）**：越界或不能精确表示即打印 `panic: … cast overflow` 并 `abort()`。
  - **默认关闭 → mode 1（wrap / saturate）**：
    - 整型窄化按位回绕：`uint8(300)` → 44，`int16(40000)` → −25536。
    - float → float 窄化静默舍入：`float32(3.14159265358979)` → `3.1415927410125732`。
    - float → int 先**饱和**到 64 位再回绕到目标宽度：NaN → 0，负数 → 任何 uint 得 0，超上界 → `INT64_MAX` / `UINT64_MAX`。故 `uint8(-1.5)` → 0，`int8(1000.7)` → −24，`int8(+inf)` → −1（INT64_MAX 回绕）。
- **整数除以 0 同样分轨**：除数是常量 0（字面量 / `const` / `let`）时编译报 `division by zero`，被除数是变量也报；除数是变量 0 时运行期抛 `division by zero` 异常。`INT64_MIN / -1` 运行期回绕为 `INT64_MIN`，`INT64_MIN % -1` 得 0。
- **内联不改变分轨**：内联（`koala` 默认开启，`--no-inline` 关闭）把实参代入后，原本的参数即使成了常量也仍按**变量**处理，走运行期路径（§11.3 函数内联）。
- **分轨是刻意设计**：同一个 cast 写成常量和写成变量可以有不同结局——`float32(2147483647)` 作为常量编译失败，作为函数参数则得 `2147483648`。测试因此也是两套：`test-kl/test_const_<src>_cast_failed.kl`（编译期报错）与 `test-run/test_cast_<src>.kl`（运行期取值，用例一律用函数参数包裹以躲开折叠）。

### 5.2 字符串到数值的解析：显式回退模式

数值构造器（`__init__`）只接受**数值** union（`int64 | uint64 | float64`），经 cast op 路径转换（§5.1）。字符串解析从构造器分离，成为数值类上的 static 函数——minimize-panic 原则（§6）与"安全 vs 易用"矛盾的唯一解。

**形状（每个主数值类同形）：**

```koala
pub class int64 : Comparable & Arithmetic & Bitwise {
    @native
    pub func __init__(x int64 | uint64 | float64) {}              // 纯数值 union → cast op

    @native
    pub static func from_str_or(s str, fallback int64, base = 10) int64 {}

    @native
    pub static func try_from_str(s str, base = 10) int64? {}
}
```

- **`from_str_or`**：主形态。裸 `int64` 返回，可直接内联算术（`int64.from_str_or("100", 0) + 200`）。失败回退到 `fallback`——**必传、无隐式默认**，失败处理写在调用点，源码可见可 grep（nothing hidden）。
- **`try_from_str`**：检测形态。`int64?` + 流式 narrowing。需要区分"解析出 0"与"解析失败"时用。
- **无裸 `from_str`**：每个调用点必须写下失败故事。
- **`base ∉ [2, 36]` → panic**：程序员 bug，与 write-after-close 同类。
- float64 同形但无 base：`from_str_or(s, fallback) float64` / `try_from_str(s) float64?`。

**安全 vs 易用裁决**：矛盾只在"隐藏"上。`T?` 挡内联算术（卡易用），panic 违反 minimize-panic（卡原则），隐式 `default = 0` 让失败无痕（卡 nothing hidden）。唯一三者兼得的形状是必传 fallback：易用性损失 = 一个参数，安全性收益 = 失败路径 100% 源码可见。

**模式演化**：旧 = panic 主 + `_or` 兄弟（`str.to_int`/`to_int_or`，legacy 冻结）；新 = `_or` 主 + `try_` 兄弟。`_or` 后缀存活，panic 主函数被废除。

**实现状态**：设计定案，未落地。当前 int64/uint64/float64 的 `__init__` 仍含 `str`（`intobj.c` 的 `int_init`/`str_to_int` 整段注释，构造器 str 路径未实现）；`from_str` 家族 src 中不存在。详见 `Koala_TODO.md` §14。

### 5.3 Implementation of the number operators

There is no promotion step. The declaration decides the types, and each later stage reads them from
it.

**Parser** (`parse_binary` in `src/parser/parser_expr.c`):

- It looks up the operator method on the left operand by name, for a number type in its class symbol
  table (a type parameter goes through `get_func_from_tp`, a trait type through
  `get_instance_method`).
- It checks the right operand with `type_spec_compatible(arg_ts, rhs->ts)`, so `uint8 + uint64`
  reports `argument type mismatch for operator '+' of type 'uint8'.`
- The result is `exp->ts = fn_sym->ret`: `int8 + int8` is `int8.__add__(rhs int64) int64`.

**IR generation** (`emit_ir_binary` in `src/parser/irgen.c`):

- `number_operand_type` picks the type both operands are cast to: the result type of an arithmetic
  operator, or the parameter of the left class's `__eq__` for a comparison, whose result is a
  `bool`.
- `cast_number_operand` inserts the `klr_build_cast`, only between values of the same kind and only
  when the type differs.

**Instruction selection and VM:** the result tag comes from the opcode, never from an operand:
`OP_INT_*` produces `TAG_INT64` and `OP_UINT_*` produces `TAG_UINT64`. `~` is split the same way:
`OP_INT_NOT` (a signed operand, `TAG_INT64`) and `OP_UINT_NOT` (a `uint64` operand, `TAG_UINT64`),
so no opcode's result tag depends on its operand (issue-95). A widened narrow operand is cast to
the dunder's return type first (`int8.__bitnot__() int64`, `uint8.__bitnot__() uint64`), so the
operand tag already matches the opcode.

**Expected type of the right operand** (start of `parse_binary`), which has two channels:

- **Literal:** when `rhs` is a literal and `lhs` is `uint64`, `rhs->expected = lhs->ts` is set
  before parsing it. So `x - 20` with `x uint64` is legal: 20 is read as `uint64`.
- **Named constant:** when `rhs` is a constant and `lhs` is not `uint64`, `rhs->expected = lhs->ts`
  is set and `rhs` is parsed again. So `INT8_MAX` in `n + INT8_MAX` with `n int8` is read as `int8`.

### 5.4 Open problem: the named constant channel (**not implemented**, `Koala_TODO.md` §17)

The first two fixes once planned here, the diagnostic and the log of `promote_integer_type`, went
away with that function. The channels above still have a gap.
`test-kl/test_number_errors.kl` records the errors of `x + UINT8_MAX` and `n + INT16_MAX`:

| Expression | Now | After the fix |
| --- | --- | --- |
| `x + UINT8_MAX` (`x uint64`) | argument type mismatch: the constant stays `int64` | legal, `uint64` |
| `x + 255` (`x uint64`) | legal, `uint64` | unchanged |
| `x + INT8_MIN` (`x uint64`) | argument type mismatch | unchanged: -128 does not fit `uint64` |
| `n + INT16_MAX` (`n int8`) | literal out of range: the constant is read as `int8` | legal, `int64` |
| `n + 32767` (`n int8`) | legal, `int64` | unchanged |

The principle: the expected type of a right operand is only a hint, not a type the user declared.
When the value does not fit the hint, the operand keeps its own type and the parameter check
decides. The assignment, `return` and argument paths have a declared target, so an out-of-range
value remains an error there.

The fix adds a check that only answers and never reports, using the range logic of `parse_lit_int`:

    static int int_value_fits(__int128 val, int bit_mode, TypeSpec *ts);

Then the named constant channel uses it in place of the `uint64` exception:

    if (rhs->kind == EXPR_ID_KIND && rhs->sym && (rhs->sym->flags & SYM_FLAGS_CONST)
        && lhs->ts->kind == TYPE_INT
        && int_value_fits(const_lit_value((VarSymbol *)rhs->sym), 0, lhs->ts)) {
        rhs->expected = lhs->ts;
        parser_visit_expr(ps, rhs);
    }

The literal channel stays as it is. The result type now comes from the declaration, so `u + 100` and
`u + UINT8_MAX` with `u uint8` are both `int64`, and the earlier difference between them is gone.
When this is fixed, move those two cases from `test_number_errors.kl` to
`test-run/test_int_mix.kl`.

---

## 6. 错误处理：C 式返回值 + panic

Koala 的错误模型是**刻意设计**，非缺口：

- **可预期的失败 = 返回值错误码**（C 风格，如 int 返回 -1）。
- **不可预期的失败 = 抛异常**：Koala 有异常机制，但非常轻量级——`panic` 函数是抛异常的唯一入口，抛出 `Exception` 对象；异常**不可恢复、不可捕获，一旦抛出必须解决**（panic 即 bug，必须改代码）。
- 明确拒绝：Java try-catch、Go defer（可读性差）、Result 式组合（作者裁定他国无更优特色解法）。
- **与 GC 的协同**是这一模型成立的关键：无析构函数 / 资源泄漏之忧，栈可直接丢弃；无捕获则无展开表，panic 真正轻量。
- bytes 错误模型定案：返回类型的方法用 panic，返回 int 的方法用 -1。
- **minimize-panic 原则（库设计，2026-09-04 定案）**：能不 panic 就不 panic——库 API 只要有替代通道（`T?`、回退值、错误码）就不用 panic；panic 仅留给 bug 类错误（非法状态、程序员错误，如 write-after-close、`base ∉ [2,36]`）。
- 可失败转换模式演化：旧模式 = panic 主方法 + `_or(default)` 变体（`str.to_int` / `to_int_or`，legacy 冻结不动）；新模式 = `_or(fallback)` 主形态 + `try_` 检测兄弟（`from_str_or` / `try_from_str`，§5.2）。新 API 一律走新模式。
- Map 返回 `T` 的方法必须文档化键缺失时的 panic 行为。
- **panic 回溯（traceback）**：panic 触发时打印 Python 风格调用栈——`Traceback (most recent call last):` 逐帧 `File "...", line N, in func` + 对应源码行，末行 `Error: <msg>`（test-run/test_traceback_lineinfo.kl 守护）。行号信息可经 `--strip-lineinfo` 剥离（klc 体积 / 隐私取舍）。`--test` 模式下 @test 函数失败同样产生 traceback（§11.8）。

---

## 7. FFI：无 unsafe、零损失

Koala 的 FFI 是独一份的简单与高性能：

```koala
link "koala_ext_native"

@native
pub func pretty(s str) str {}
```

- 模块声明 `link "库名"` + `@native` 函数（普通 Koala 签名），**编译器独占桥接**。
- 类型系统信任声明签名，用户从不触碰桥接代码——`unsafe {}` 存在的理由（人在绕过类型系统）被结构性消除。
- **内存层同样无 unsafe**：shadowstack 将 C / native 代码分配的对象注册为 GC root——native 侧分配的对象与 `.kl` 中分配的命运完全一致，无"记得释放"规则。对照：JNI 局部/全局引用、Python C API 引用计数、Go cgo handle table 均需手动管理。
- 对照：Java JNI（句柄仪式）、Go cgo（栈切换开销）、Rust（强制 unsafe + transmute）、Python ctypes（运行时 marshal）。
- 标准库即活证据：`src/modules/*.c`（builtin.c / os.c / time.c / format.c）与 `src/objects/*.c`（类型方法表）直接实现 Koala 签名函数。

### 7.1 三种函数：三档绑定规则

Koala 的函数按声明方式分为三种，**声明与实现分离，实现的位置分三处：字节码、C 库、编译规则**。模块加载期的绑定规则：

| 声明 | body | 找到 C 注册实现 | 未找到 | 被调用时抛异常语义 |
|------|------|----------------|--------|--------------------|
| 无注解（普通函数） | 编译为 code 字节码，VM 执行 | C 实现覆写字节码（热路径优化入口） | — | — |
| `@native` | 必须为空 | 绑定 C 实现 | 填 `not_impl` 占位对象，**警告**不阻断 | 抛 `Exception("function xxx in xxx is not implemented.")`——"用户需要实现它"（欠账） |
| `@intrinsic` | 必须为空，调用点由编译器改写为专用指令 | 绑定 C 实现（双栖：泛型/trait 分发的运行时真身） | 填 `intrinsic_not_impl` 哨兵，**静默不警告** | "编译器 bug"（哨兵） |

设计要点：

- **`@intrinsic` 的双重存在**：单态调用（静态类型已知）在编译期被改写为专用指令，函数消失；泛型 / trait 分发（如 `max[T : Comparable]` 内的比较）编译期类型未知，走 intf-table 槽位，需要 C 真身——故 builtin 值类型的比较族等天生是"编译期 intrinsic + 运行时 native"的双栖方法。
- **关键的非对称性**：`@native` 缺失必须警告——欠账要被看见；`@intrinsic` 缺失保持沉默——纯编译期存在是合法形态，不是债。
- **空 body 静默执行被结构性消灭**：任何槽位加载完成后必为可调用的实体（真实现或哨兵），不存在"空字节码悄悄返回垃圾值"的暗道。
- **哨兵与部分 trait 实现共用机制**（见 §4）：`not_impl` 同时承担"native 欠账"与"trait 未实现方法"两种占位，真实调用才 panic。
- **`@intrinsic` 为 builtin 专属**：编译器只认识内建名字的改写规则，非 builtin 模块不得声明；门禁一立，哨兵的"compiler bug"责任归属永远为真。

### 7.2 C 侧实现命名规范

`@native` 方法的 C 实现（注册进类 `MethodDef` 表的函数）统一命名为 `_类名_方法名`——前置下划线 + 类名 + 方法名，dunder 去首尾双下划线（如 `__str__` → `_list_str`），并声明 `static`，可见性限于定义文件。`kl_` 前缀保留给跨文件暴露的公共 API（`kl_new_list` / `kl_free_str` 等），不参与本规范。

样例（`src/objects/listobj.c`）：

```c
static MethodDef list_methods[] = {
    { "append", _list_append }, { "pop", _list_pop },       { "__len__", _list_len },
    { "__str__", _list_str },   { "extend", _list_extend }, { NULL },
};
```

**类型定义统一用 `DEFINE_TYPE` 宏，不手写 `TypeObject` 初始化器**：

```c
DEFINE_TYPE(str, TP_FLAGS_CLASS, 0, _str_methods);
```

展开为 `TypeObject str_type`（name / flags / priv_size / methdefs 一次配齐）。协议 dunder（`__str__` / `__getitem__` / `__contains__` 等）直接作为普通方法注册进 `MethodDef` 表，不再走独立的 SeqMethods 结构。

### 7.3 协议的统一表示：槽（slots）

**协议是概念，结构体只是实现载体之一——Koala 删掉了载体，只留概念。** Hashable / Equatable / Comparable / 算术 / 位运算 / Sequence / Mapping / Printable 这些协议依然存在，其定义就是槽 id 的命名分区（`SlotId` 枚举：`SLOT_ADD..SLOT_MOD` = 算术、`SLOT_SHL..SLOT_BIT_NOT` = 位运算、`SLOT_LEN..SLOT_SET_SUB` = 序列/映射）加上语言侧的 dunder 名；trait 系统是这些协议的语言层投影。协议的边界本来就是方法签名的集合，用槽分区表达，概念与实现一一对应，无翻译损耗。

**实现上不再为每个协议铸造 C 结构体**：`TypeObject` 上的协议函数指针字段（`hash` / `cmp` / `str` / `call`）与 `ArithmeticMethods` / `BitwiseMethods` / `SeqMethods` / `MapMethods` 全部移除，`slots[SLOT_MAX]`（元素为 `Object*`，即 CFuncObject 或 CodeObject）成为唯一分发源，MethodDef 是唯一注册通道。`__init__` / `__fini__` 同样只是普通方法，无特殊地位。

反面对照：CPython 双轨制——`tp_as_number` / `tp_as_sequence` 等 C 槽结构 + `__dunder__` 方法并存，`typeobject.c` 靠数千行 `slot_tp_*` 蹦床同步两轨（classic classes 遗留 + C API 稳定承诺的产物）。双轨在 Koala 中还意味着按字节偏移回写协议字段的脆弱绑定机制。统一槽 = Lua（metatable 即普通值）/ JVM（vtable 统一分发）模型。槽分发与三档绑定模型自洽：协议函数指针曾是游离其外的隐藏路径，违背 nothing hidden。

**性能**：原路径两层间接（协议字段 → 蹦床 → 重复 `kl_typeof` → slots[] → 实现）变一层（slots[] → Object → 实现），热路径受益最大（dict 的 `hash()` / `__eq__`、循环的 `len()`）。若 profile 显示 TValue 打包仍嫌贵，逃生门是第三档 intrinsic（槽打标记、VM 走 C switch），而非退回双轨。

**槽位按热度排布**（与 vm_ops.h 指令分层同一纪律，见 §11.7；分层依据是执行频率，是槽布局自身的设计，不依赖某槽是否已有对应指令）：hot 槽（比较协议 `SLOT_EQ..SLOT_GE` + `SLOT_HASH`）占前 56 字节——一条 cache line 内，dict 探测的 hash + eq 永不越线；warm 槽居第二线：序列协议（`SLOT_LEN` / `SLOT_GET_ITEM` / `SLOT_SET_ITEM` / `SLOT_CONTAINS`）、切片协议（`SLOT_GET_SLICE` / `SLOT_SET_SLICE`）、映射下标（`SLOT_GET_SUB` / `SLOT_SET_SUB`）、算术族中最热的 `SLOT_ADD`；cold 槽殿后：`SLOT_STR`、其余算术（`SLOT_SUB..SLOT_NEG`）、位运算族（`SLOT_SHL` / `SLOT_SHR` / `SLOT_BIT_AND` / `SLOT_BIT_OR` / `SLOT_BIT_XOR` / `SLOT_BIT_NOT`）。`EQ..GE` 连续且 EQ 打头，保留 richcmp 按 `SLOT_EQ + op` 寻址的约定。槽 id 仅运行时按 dunder 名绑定，不进字节码序列化，重排不破坏 .klc 兼容。

**唯一例外**：`gc_mark` 保留为 C 函数指针——纯 GC 引擎内部回调，无 Koala 语义，不进方法表（已作为 `DEFINE_TYPE` 的参数）。C 侧快速分配器（`kl_new_bytes` 等）绕过 `__init__` 直铺内存，属设计内行为，不受影响。

### 7.4 手动泛型展开：`@specialized` 注解与擦除兜底

**泛型默认擦除；想要单态，显式注解——一个注解、两个形态、类与函数两种声明。** `list[T]` 永远是单一 `list_type`、TValue 打包存储、擦除语义，不做任何隐式特化（对照 .NET / Swift 把特化做成用户不可见的优化，违背 nothing hidden）。注解按**放置位置**分流两种行为，类与函数各得其所，合起来是 C++ 特化能力的完整版图（显式实例化 + 全特化 × 类模板 + 函数模板）——但 ODR 陷阱、声明顺序规则一个没带过来。**注解实参只允许基本类型**（int/int8/16/32/64、uint 族、float 族、bool 等基本类型），Ref 类型（用户自定义 class）不允许——特化服务于密集存储，用户类型无密集表示可换，强制走擦除路径。

```koala
@specialized(list[int64])                        // 映射：具体类认领一个实例化
pub class int64list : MutableSequence[int64] { ... }

@specialized(Foo[int], Foo[float64])             // 生成：泛型类列出要物化的实例化
class Foo[T: Arithmetic] { ... }

@specialized(int, uint, float)                    // 生成：泛型函数同理
pub func max[T: Comparable](x T, y T) T { ... }
```

| ↓ | 泛型声明上：**生成** | 具体声明上：**映射** |
|---|---|---|
| **类** | 编译器合成类（C++ 显式实例化 `template class Foo<int>;`） | 手写密集表示（C++ 全特化 `template<> class vector<bool>`） |
| **函数** | 编译器合成函数体（C++ `template int max<int>(int, int);`） | 手写算法（C++ `template<> int max<bool>(bool, bool)`） |

对称破缺一眼可见：**类侧主打映射（换表示），函数侧主打生成（换单态代码）**——函数没有表示可换。

**文法**：`annotation := '@' IDENT | '@' IDENT '(' typespec-list ')'`——逗号分隔、至少一项；单行多个实例化是重复注解的语法糖，关联唯一性按实例化逐条判定（同行重复、跨行重复一概由“第二次关联报错”接住）。实参是真 typespec，由标准解析器解析（与 `var f Foo[int]` 同一条路），编译器零拼接；`max[int64]` 无论符号是类还是函数都长得像实例化，符号种类在注解处理时才分流——文法零分支。

**关联机制（两形态共享）：注解即开关，拼写只是查询触发器；关联点是符号，不是 typespec。** 注解实参 `Foo[int]` 由标准 typespec 解析器解析成一个真实例化——编译器零拼接；注解处理时不设 origin 指针、不做任何 typespec 转化，而是把这个实例化 typespec 的 **sym_id 直接关联到具体类的符号**——Bar 这个符号由此被两个 typespec 关联（它自己的与 `Foo[int]`），二者彻底分离，唯一连接点是符号（一个符号挂多个 typespec 在 Koala 已有先例：KlassSymbol 的 `ts` 与 `instance_ts`）。此后代码中任何 `Foo[int]`（注解位、构造点、嵌套泛型如 `dict[str, list[int64]]`）走既有的 create-or-find 路径命中**同一个符号**——与直呼类名 `int64list(...)` 收敛到同一构造器、同一对象、同一 `typeof`；typespec 本身原样保留，报错与调试显示用户书写的样子。**未关联则照常实例化并擦除，是合法的普通实例化，不是错误**。类型的同一性由符号相等判定——类型系统既有判据，两个 typespec 一个符号即同一类型；决定 `Foo[int]` 含义的是可见的注解集合（可 grep、出处可在报错中指名），不是拼写本身——C++ 显式特化同款语义（`vector<bool>` 的特殊含义来自那条特化声明，而非拼写）。**推断与显式同路**：推断得到的实例化同样经此解析——`list(1, 2, 3)` 推出 T = int64 后构造的 `list[int64]` 走同一条 create-or-find 路径，命中同一符号、得到 int64list。机制对实参来源无感知（显式书写、推断所得、别处传入一律同规则）——区分来源需要额外的 provenance 追踪，违背零机制。由此闭集数值 list 在注解可见处**事实默认密集**（标准库自带注解，用户零拼写成本）；泛型体内的 `list[T]` 恒擦除的正解是：类型变量实参构不成具体实例化、无从关联——分界线是**具体 vs 类型变量**，而非显式 vs 推断。擦除兜底保留给两种情形：实参含类型变量，以及关联不存在（元素类型不在闭集、注解不可见）。

**合法性大多由既有机器代持。** `@specialized(list[int64])` 的实参是一个真 typespec：元数校验、“首个必须是泛型声明”由实例化符号创建路径原生完成；类型变量实参在注解位无作用域，符号解析自然失败。剩余 checker 规则映射形态三条——实参必须是**完整实例化**（裸 `list` 拒绝）、宿主必须是**具体声明**、同一实例化的符号关联只能建立一次（第二次关联即冲突报错并指名两个出处——唯一性检测由符号关联天然承担，无需链接期去重）。映射后实参元组成为惰性标签，成员解析一律以符号为准（具体类、非泛型），不走泛型替换路径。嵌套实参如 `Foo[list[int64]]` 因此合法且良定义：键的解析与代码中任何 typespec 同规则（内层映射先归约，键 = (Foo, int64list)），组合性免费获得。`@specialized` 是 class 上唯一的注解（`@native` 只出现在方法 / 函数上），也出现在泛型 func 声明上；klc 条目存一个可选属性即可，无注解列表机制。**注解实参限基本类型**：`@specialized(list[int64])` 合法，`@specialized(list[MyClass])` 拒绝（MyClass 是 Ref 类型，无密集表示可换，强制走擦除路径）。

**生成形态：编译器替你写 Bar。** 注解挂在泛型声明自身上，编译器对每个列出的实例化做一次 AST 替换（`T := int`），合成出它本该让你手写的具体声明，再走**现成的标准流水线**（check→irgen→isel）：`Foo[T]` 里的 `x + y` 替换后静态解析为 int 加法，isel 直落 `OP_INT_ADD`；约束（`int : Arithmetic`）在同一流水线里自然校验；生成声明显示名诚实（`Foo[int]`，内部命名与可达性见下文）——这是 C++ 显式实例化（`template class Foo<int>;`）的注解版。机制上生成与映射**共享同一台关联机器**：合成出具体类后，实例化符号的 sym_id 照映射形态的规则关联到合成类的符号——两个形态的差别只在具体声明从哪来（手写或合成）。它把“用户要写重复代码”这笔税在**编译器可改写的范围内清零**：一个 20 方法的 `Matrix[T]` 要单态，不再手抄 20 个方法；手写具体类自此只剩一种不可替代的用途——**换物理表示**（注解只做映射，不替你写存储：`int64list` 的裸 `int64_t[]` 仍要手写）。

**泛型函数：矩阵补全，机制账诚实交一笔。** 函数侧主打生成，省的不是代码行数，是 **body 里每条指令的分发**：擦除的泛型体内 `x < y` 是 itable 查找加间接调用，生成的 `min[int64]` 直落 `OP_INT_LT`，调用点本身仍是 rel32 直调——内建实参出类型化指令，用户类型走 slots，**泛型性（itable）一行不剩**。生成体完全具体，因此**不依赖擦除分发轨的成熟度**——@specialized 可作为泛型函数先行落地的路径，不必等擦除轨补齐。映射形态在函数侧退居小众位：给某一实例换算法（C++ 函数模板全特化的经典用途，如 `float32` 走特殊路径的 `max_f32`），外加唯一一条函数侧专属规则——**签名匹配**（具体函数签名 = 泛型签名替换后的形状；类侧无此条，构造器签名天然由 `__init__` 对齐）。机制成本：函数调用不产生 typespec，搭不上实例化符号缓存的便车——需要 **FuncSymbol 上一张特化表**（注解填充、klc 持久化，与既有的注解属性机制同款）加**调用解析里一个查询**：推断实参全具体 → 查表命中则直调特化符号，未命中照旧擦除泛型调用。`max(1, 2)` 推出 T = int64 → 同一查询 → 直调 `max[int64]`——provenance-blind 原样继承。查询必须长在 **checker 的共享调用解析**里（而非源码级钩子）：生成体走标准流水线，体内对其他泛型函数的调用经同一条路解析——`max[int64]` 的 body 内 `x > y` 经 `Comparable` intf-table 解析为 `OP_INT_GT`，**泛型性一行不剩**——若 body 调另一 `@specialized` 泛型函数，实参已具体同样直调特化符号，**“内层先归约”由此从嵌套 typespec 延伸到调用图**。递归自动安全（生成体的递归调用解析回自身，替换已具体）；实例化集合 = 注解集合，**编译时间有界是构造性保证**——C++ 模板爆炸的根源是自动传递物化一切，这里传递的是解析，不是物化。泛型类里的方法随类生成整体覆盖；方法自带类型参数的形态若将来出现，函数规则一字不差。

**Implementation status of generic functions (2026-11-01): an IR clone, not an AST substitution.** What is implemented differs from the two paragraphs above in the mechanism; the user-visible behavior (`max(1, 2)` calls `max[int64]`, the body is fully concrete, the instantiation set = the annotation set) is as designed, but only for top-level generic functions: generic classes and traits are neither generated nor mapped, they always use type erasure, and `@specialized` on a class or a method is ignored with a warning (traits take no annotation in the grammar).

- **Generation clones the IR of the generic body** (`src/klr/specialize.c`, driven by `emit_specialized_funcs()` in `irgen.c`). Each listed instantiation is declared with the other functions (signature from the parser's specialized `FuncSymbol`, so a call before the generic declaration works); after all bodies are emitted the generic IR is cloned into it: every instruction is copied with its types specialized, the CFG edges are copied, and the front-end supplies the symbol lookups through `KlrSpecializeHooks`. The check is not rerun on the clone: the generic body was checked once against the bounds.
- **No specialization table: routing is by mangled name.** `max[int64]` is the function `max_int64` (`mangle_func_name()`: `pow[T, U]` at `[int64, float64]` → `pow_int64_float64`). A call whose inferred (or explicit) type args are all concrete looks this name up in the module, then in the generic function's package; found → a direct call, not found → the erased call. So the mapping form needs no annotation: a hand-written `abs_int64(a int) int` beside `abs[T]` is routed to by `abs(10)`, the "generic shell" pattern of `std/builtin` (`abs`, `pow`). An `@specialized` function and a hand-written one of the same name are a redefinition error. Generated functions have this ordinary name, not a `__xxx__` magic one, and are reachable by it.
- **Calls in the body are re-resolved in the clone.** A call whose type args contain type variables is never routed when the generic body is compiled (it stays an erased call); its type args are kept on the call instruction, and the clone resolves the call again with the concrete type args by the same name lookup. This is where "inner first" happens: `quad[int64]` calling `twice(twice(x))` calls the hand-written `twice_int64`, std's `min`/`max` become `min_int64`/`max_float64`, and a recursive call resolves to the clone itself.
- **Type-variable values become values of the concrete class.** An intf call on a `T` receiver (`x.to_str()` with `T : ToString`) is devirtualized to the class method (`int64:to_str`). Where a `T` value goes into a trait (a local, a param, a return, ...), irgen emits `cast %x T to Trait`, a move in the generic function, which the clone turns into a `make_intf` of the concrete class. The clone is an ordinary function whose IR is the IR hand-written code for the concrete type has, with no type variable left: generic instances in the body (`list[T]`, tuples, dicts, generic classes and traits, nested and optional ones) become the front-end's instances for the concrete args (`list[int64]`), an intf call on a trait instance calls the intf of the concrete instance (`Sequence<j>:len`), and since an instance is only a type for checking, generic classes and traits are still not specialized: their methods and intf indices stay the erased ones.
- **Open items** (erased track still crashing on a `T` value used as an intf value, untested devirtualization fallback, `T?` → `Trait?`, mangling of non-class type args) are in `Koala_TODO.md` §40.

**生成物的命名与可达性：dunder 名 + pub 供链接 + magic 挡名字。** 自动生成的类与函数取名 `__xxx__`、同时 pub——但 **pub 管链接，不管访问**：职责是随模块导出、klc 持久化（magic 标记一并序列化）、跨模块关联解析可寻；挡住源码级按名引用的是 magic——表达式调用位与 typespec 位都不行（`__Foo_int__` 不能出现在类型注解里），**入口只有一个：实例化拼写**。与映射形态构成原则性不对称——映射宿主是手写一等公民（正常名，类名与拼写两个入口），生成物是编译器产物（单一入口）；想要可命名的类就自己写，用户的依赖面收敛为“自己的拼写与自己的注解”，编译器命名方案因此不构成公共 API。两态测试随之更干净：注解关掉时符号根本不存在，开着时不可名——开关任何一态都无法按名依赖生成物。名字从来不是查找键（关联按 sym_id、特化表按（泛型，实参）），**mangling 防碰撞因此不是正确性约束**：两个模块各自的 Foo 各生成 `__Foo_int__` 互不相扰（各自 symtab，永不按名合并）。命名分两层——内部名 `__xxx__`（symtab / klc 标识，裸工具可见，同 nm 看 C++ mangled 名），显示名 = 实例化拼写（`Foo[int]`，typeof 与诊断用，名字诚实）。

**magic 按符号划界，不按名字形状。** 生成物的不可调用来自 magic 标记，而非 dunder 拼写——直接调用禁令的适用对象始终是三类符号：内置运算符钩子（§3 的语法糖专用族）、内置协议 magic dunder（`__str__` 字符串转换、`__init__` 构造等，禁 `obj.__xxx__()` 这条 dot 路径）、@specialized 自动生成的类与函数。**用户自写的 `__foo__` 是合法声明、普通可调用的符号，不做任何拒绝**——dunder 名字形状本身不构成 magic。先例同款：JVM synthetic 成员在 class 文件里而不在源语言里，C++ 显式实例化符号有外部链接而 mangled 名用户写不出；Koala 用 dunder 当 synthetic 标记还有一层便宜——`__xxx__` 本就按 IDENT 正常 lex，lexer 零改动。

**密集类是普通类，不是新的语言实体。** 可直接构造（`int64list(1, 2, 3, x)`）、可注解、可导入、`typeof` 诚实返回 `"int64list"`；删掉注解，坏掉的只是 `list[int64]` 这个拼写，类本身毫发无损——部署顺序因此是"类先行，映射后补"。对照：Java `IntStream` 家族是擦除默认 + 手写特化但无映射语法（Valhalla 想补的正是这块）；C++ `vector<bool>` 特化换表示但同名静默坑人——Koala 用显式注解 + 独立类名，替换关系全程可 grep。

**映射随 pub 声明的 import 全局生效。** 凡能见到泛型声明的地方，见到的是同一个映射（依赖模块先行加载，其关联先就位——类的 typespec→符号、函数的特化表同批）；两个 pub 声明 claim 同一实例化在 checker 期即冲突报错并指名两个出处——标准库先占位，对 `list[int64]` 的劫持自动被堵死；第三方给未被认领的泛型做映射合法（Julia 式开放），风险由重复检测兜住。

**兄弟类架构由实例布局钉死，继承被禁止。** C 方法经 `SELF_AS` 直读实例布局，一个 TypeObject 只能对应一种物理表示——裸 `int64_t[]` 与 `TValue[]` 是两种布局，必然两个 TypeObject；若密集类继承 list，list 的 C 方法会把裸数组当 TValue 数组读，内存破坏。互操作只走 trait 边界：两种表示都实现 `MutableSequence[Elem]`，`int64list.extend(list(1, 2))` 在 `Iterable[int64]` 边界上逐元素转换（裸 ↔ TValue——这是位宽转换，非 §2.5 所拒绝的堆装箱：TValue 本就内联携带值，密集类消除的是 16 B → 8 B 的位宽浪费）；泛型代码 `func f[T](l list[T])` 永远只吃擦除的 list，想同时吃两种表示，参数写 `Sequence[T]`。副作用是正面的：API 被推向 trait 参数风格。

**首期三件套**（bytebuf 模式：`DEFINE_TYPE`、gc_mark = NULL、注册 builtin.c 类型表、方法按 trait 声明顺序全量 `@native` 空体声明）：

| 类 | 存储 | 密度 |
|----|------|------|
| `int64list` | 裸 `int64_t[]` | 8 B/元素，TValue 打包的一半 |
| `float64list` | 裸 `double[]` | 8 B/元素 |
| `boollist` | 位压缩 `uint64_t[]` | 1 bit/元素，TValue 打包的 1/128 |

`boollist` 的窗口以比特为单位：start / end 是比特下标，pop-head 依旧 `start++` 不搬移；`__contains__(true)` 可按字 OR 扫描，一次跳 64 个元素。三件套与 `ByteBuf`（`MutableSequence[uint8]`）同属密集容器家族：各成一等类、显式选择存储，`list[T]` 永远是泛型兜底；ndarray 将来是同族成员（自带对齐存储，list 不为 SIMD 预付设计）。闭集按需生长——加一个特化 = 写一个类 + 一行注解，语言核心零改动（`float32` 大概率是第四行）。

**诚实弱点**（接受而非掩盖）：双名同步（注解与类名共同维护，注解可 grep 缓解）；赋值悬崖大幅收缩（推断同路后 `let l list[int64] = list(1, 2, 3)` 两侧落同一符号，合法——残余悬崖只剩未注解空容器：`let l = list()` 无从推断 T，保持擦除，之后再赋给 `list[int64]` 报错；修法是声明处注解，注解驱动的推断同样走关联）；无结构一致性检查（密集类漏声明某 trait 方法，用到才报——v1 靠约定对齐 list 的 API 面，v2 可选 checker pass 比对签名）；生成体的报错映射（编译失败须定位回泛型源码并附 “in instantiation max[int64]” 上下文——C++ 模板报错之痛的微缩版，但有界：只发生在被注解的实例化上，永不扩散到传递闭包）。

落地顺序：注解文法 `@ident(typespec-list)`（实参即实例化 typespec，复用标准解析器，零拼接）→ checker 在注解处理时将实例化 typespec 的 sym_id 关联到宿主符号（映射形态校验：完整实例化、宿主具体声明、关联唯一、实参符号可见性不低于宿主；函数映射形态加签名匹配）→ 生成 pass（泛型宿主：克隆声明 AST、替换类型变量、过标准流水线——类与函数同一个 pass，操作对象从 ClassDecl 换成 FuncDecl；产物 dunder 命名、pub 仅供链接、magic 挡源码引用）→ FuncSymbol 特化表 + 共享调用解析里的查询（传递归约的落点）→ klc 持久化 → 实例化解析处符号即映射（create-or-find 既有路径，零转化；成员解析一律以符号为准）→ 三件套实现 → 两态测试（`test_specialize.kl`：同一文件注解开 / 关都编译通过且行为一致，唯一可观察差异是 `typeof`，含推断用例）。运行期与 VM 零改动——关联完成后 `list[int64]` 的符号就是普通 klass，走现成的类型调用机器；生成的 `max[int64]` 是普通函数，走现成的直调机器。

---

## 8. 标准库设计（libs/std）

**包地图（libs/std/__ws__.toml）**：8 个 package——`builtin`（零依赖根包）、`fs`（依赖 io/os）、`io`（唯一纯 Koala 包，零 `@native`）、`os`（依赖 builtin/io）、`sys`（依赖 builtin/os/io/fs）、`time`（依赖 builtin）、`ut`（依赖 builtin）、`prelude`（依赖 builtin/io/fs/sys；向用户 top-level 贡献 `print` / `open`，§8.12）。官方发布库（encoding/bin、base64、hex、pretty）在 libs/koala，见 §9。

### 8.1 透明核心

**所有内建类型都在标准库的 `.kl` 源文件中声明**（libs/std/builtin/*.kl）——对比 Go（编译器魔法）、Rust（lang items）、Java（原始类型特殊化），Koala 语言核心零暗角。C 后端实现位于 src/modules/（模块级 native）与 src/objects/（类型方法表）。

**Builtin 包自举（里程碑）**：`std/builtin` 是独立 package，不依赖任何 package（依赖 = ∅）。它提供 Koala 标准库最基础的 API 与声明，但从 VM 的视角看，它不是特殊模块。

VM 初始化时不需要预加载 `std/builtin`。当某个模块依赖它时，由普通 module loader 沿 dependency graph 自动加载。`src/runtime/vm.c` 中的 `load_modules()` 已移除对 `std/builtin` 的预加载，并通过实测验证：即使不预加载 `std/builtin`，程序仍可正常运行；需要时由普通 module loader 自动加载。

自举链条为：

```text
koalac --build-stdlib
        ↓
std/builtin → builtin.klc
        ↓
普通 dependency
        ↓
普通 module loader
        ↓
VM
```

§8.8 的 top-level prelude 同样遵循这条普通路径：prelude package 是用户模块的隐式依赖，由同一个 module loader 加载，而不是 VM 启动阶段的特殊机制。

这使运行时与标准库彻底解耦：

* `std/builtin` 是普通 package；
* 零依赖使它成为标准库 dependency graph 的根包；
* package 加载统一由 module loader 处理；
* VM 不包含针对 `std/builtin` 的特殊加载逻辑；
* `@intrinsic` 等编译器专属行为是声明与编译器语义的属性，而不是 package 的特殊运行时地位。

换言之：

> **builtin 在语言与标准库层面是基础，但在 VM 模块加载层面不是基础。**

**最底层是依赖图的根节点，而不是加载器里的特殊地位。**

即：

```text
compiler  ↔  intrinsic
stdlib    ↔  package
loader    ↔  dependency
VM        ↔  runtime
```

各层各司其职，`std/builtin` 与其他 package 在运行时遵循统一的模块加载机制。


### 8.2 Trait 层

| Trait | 职责 |
|-------|------|
| `any` | 空根（自动遵循三契约的载体） |
| `Equatable[T]` / `Comparable[T]` / `Hashable` / `Printable` | 值契约 |
| `Arithmetic[T]` / `Bitwise[T]` | 算术 / 位运算能力契约（泛型约束用；必须声明才满足约束；见 §3） |
| `Iterable` / `Iterator` | 迭代协议（`Iterator[T]`: has_next / next_strict / next；`Iterable[T].iter(step = 1)`，§8.5） |
| `Sequence` / `MutableSequence` | 序列与可变序列协议 |
| `Map` / `Set` | 映射与集合协议 |
| `ToString` | 无损字符串转换契约（`to_str()`），与 `Printable`（显示用 `__str__`）分立 |
| `Reader` / `Writer` / `Seeker` / `Closable`（std/io） | 流协议四件套（§8.9） |

命名分层原则：**trait 层用跨语言惯例**（Java/Rust 风格的 `remove` / `remove_or`），**class 便利层对齐 Python**（`setdefault` / `update` / `fromkeys`）。

### 8.3 容器协议

Koala 容器 trait 遵循**有度扁平**（LW-OOP）设计原则：不学 Java/Kotlin/Swift/Python 的 5–6 层深塔，也不学 Go/Rust 的零层次平面。层级结构：

```
Iterable[T]
├── Sequence[T]
│   └── MutableSequence[T]
├── Map[K, V]
│   └── MutableMap[K, V]
└── Set[T]
    └── MutableSet[T]
```

每层有独立语义贡献，无装饰性中间层（如 Java `AbstractList`）。

| Trait | 继承 | 方法数 | 核心语义 |
|-------|------|--------|----------|
| `Iterable[T]` | — | 1 | 遍历（`iter(step=1)` → `Iterator[T]`；普通方法，非 dunder） |
| `Sequence[T]` | `Iterable[T]` | 5 | 只读序列：长度、成员判定、下标访问、搜索 |
| `MutableSequence[T]` | `Sequence[T]` | 7 | 可变序列：写入、追加、插入、删除、清空 |
| `Map[K, V]` | `Iterable[(K, V)]` | 8 | 只读映射：长度、成员判定、下标读取、视图、安全读取 |
| `MutableMap[K, V]` | `Map[K, V]` | 4 | 可变映射：写入、删除、清空 |
| `Set[T]` | `Iterable[T]` | 7 | 只读集合：长度、成员判定、代数运算、子集判定 |
| `MutableSet[T]` | `Set[T]` | 4 | 可变集合：增删、批量添加、清空 |

**设计原则**：

- trait 之间可以继承，class 都是 final 的（不可继承覆写）。
- 每层 trait 必须有独立语义贡献，不做纯装饰层。
- 扁平化要有度——介于 Java/Python 式深塔与 Go/Rust 式零层次之间。
- 易用性第一，对齐 Python 语义直觉：所有容器方法都放在 trait 层，用户期望直接能调用。

**Sequence[T]**（5 方法）：

| 方法 | 签名 | 说明 |
|------|------|------|
| `len` | `() int` | 元素数量，O(1) |
| `__contains__` | `(item T) bool` | 成员判定，支撑 `in` 语法 |
| `__getitem__` | `(index int) T` | 下标访问，支撑 `a[i]` 语法；越界 panic |
| `index` | `(value T, start=0, end=-1) int` | 首次出现位置，未找到返回 -1 |
| `count` | `(value T, start=0, end=-1) int` | 出现次数 |

切片钩子 `__getslice__(r slice)`（支撑 `a[i:j]` 语法）与 `rindex` 不进 trait 方法数，由各内建序列类直接实现。

实现者：`str`、`list`、`tuple`、`bytes`、`range`。

**MutableSequence[T]**（7 方法，继承 Sequence 全部方法）：

| 方法 | 签名 | 说明 |
|------|------|------|
| `__setitem__` | `(index int, value T)` | 下标赋值，支撑 `a[i] = v` |
| `append` | `(value T)` | 追加到末尾 |
| `extend` | `(items Iterable[T])` | 批量追加 |
| `insert` | `(index int, value T)` | 指定位置插入 |
| `remove` | `(value T)` | 删除首次出现，缺失 panic |
| `pop` | `(index = -1) T` | 按下标弹出并返回，默认末尾 |
| `clear` | `()` | 清空 |

切片赋值钩子 `__setslice__` 与 `reverse` 由具体类（`list` 等）直接提供（trait 用 Rust 风格 `append`、`list.kl` 仍是 `push` 的对齐挂账见 Koala_TODO §16.3）。

实现者：`list`。

**Map[K, V]**（12 方法）：

| 方法 | 签名 | 说明 |
|------|------|------|
| `len` | `() int` | 键值对数量 |
| `__contains__` | `(key K) bool` | 按键判定（覆写 Iterable 的 `(K, V)` 检查，同 Python `key in dict`） |
| `__getitem__` | `(key K) V` | 按键读取，支撑 `m[key]`；缺失 panic（与 Sequence 共名，按键重载） |
| `__setitem__` | `(key K, value V)` | 按键写入，支撑 `m[key] = v` |
| `keys` | `() Sequence[K]` | 键视图 |
| `values` | `() Sequence[V]` | 值视图 |
| `items` | `() Sequence[(K, V)]` | 键值对视图 |
| `clear` | `()` | 清空 |
| `remove` | `(key K) V` | 删键返值，缺失 panic |
| `remove_or` | `(key K, default_value V) V` | 删键返值，缺失返回默认值 |
| `get` | `(key K) V?` | 安全读取，返回可选类型，配合 `if let` |
| `get_or` | `(key K, default_value V) V` | 安全读取，缺失返回默认值 |

实现者：`dict`（插入序哈希映射）。

**Set[T]**（7 方法）：

| 方法 | 签名 | 说明 |
|------|------|------|
| `len` | `() int` | 元素数量 |
| `__contains__` | `(v T) bool` | 成员判定，支撑 `in` 语法 |
| `is_subset` | `(other Iterable[T]) bool` | 子集判定 |
| `is_superset` | `(other Iterable[T]) bool` | 超集判定 |
| `union` | `(other Iterable[T]) Set[T]` | 并集，返回新集合 |
| `intersect` | `(other Iterable[T]) Set[T]` | 交集，返回新集合 |
| `diff` | `(other Iterable[T]) Set[T]` | 差集，返回新集合 |

**MutableSet[T]**（4 方法，继承 Set 全部方法）：

| 方法 | 签名 | 说明 |
|------|------|------|
| `add` | `(v T) bool` | 添加元素，返回 true 表示新插入 |
| `update` | `(items Iterable[T])` | 批量添加 |
| `remove` | `(v T) bool` | 删除元素，返回 true 表示曾存在 |
| `clear` | `()` | 清空 |

实现者：`hashset`（哈希集）、`TreeSet`（有序集，按 `Comparable` 排序）；trait 不含 `sym_diff`，对称差由具体类提供。

**协议—槽—指令三层对应**（容器 op 重构，opcode_list.h 1914–2157）：

语法钩子在 trait / SlotId / VM 指令三层一一对应，无翻译损耗：

| 语法 | trait 钩子 | SlotId | VM 指令 |
|------|-----------|--------|---------|
| `a[i]` | `__getitem__` | `SLOT_GET_ITEM` | `OP_SEQ_GET`（+ `_IMM` 常数下标变体） |
| `a[i] = v` | `__setitem__` | `SLOT_SET_ITEM` | `OP_SEQ_SET`（+ `_IMM`） |
| `a[i:j]` | `__getslice__` | `SLOT_GET_SLICE` | `OP_SEQ_GET_SLICE` |
| `a[i:j] = v` | `__setslice__` | `SLOT_SET_SLICE` | `OP_SEQ_SET_SLICE` |
| `m[k]` | `__getitem__`（按键重载） | `SLOT_GET_SUB` | `OP_MAP_GET` |
| `m[k] = v` | `__setitem__`（按键重载） | `SLOT_SET_SUB` | `OP_MAP_SET` |
| `for x in seq`（Sequence 快速路径内部取长） | `len()`（普通方法） | `SLOT_LEN` | `OP_LEN`（内部指令；用户 `x.len()` 直落 resolved call） |
| `x in y` | `__contains__` | `SLOT_CONTAINS` | `OP_CONTAINS` |

- **Collection 删除在指令层的投影**：`OP_CONTAINS` 是跨 Seq/Map/Set 的通用指令（`SLOT_CONTAINS` 由序列与映射协议共享），语法级分发天然覆盖三分支，不依赖类型层超类。`OP_LEN` 自顶层 `len()` 删除（2026-10-02）后收窄为 for-each Sequence 快速路径的内部取长指令；`OP_HASH` 已退役，dict 下标内部经 `SLOT_HASH` 完成键哈希。
- **指令语义 = 槽分发的语义锚点**：现役 TARGET（`OP_SEQ_GET/SET` 族、`OP_LEN`）经 `kl_slot_call_*` 走统一槽表——与 `OP_NUM_*` 家族同一模式，无双轨。
- `OP_SEQ_SET` 带写屏障，`OP_SEQ_GET` 只读无屏障；IMM 变体（signed 8-bit）服务 `t[0]` / `t[1]` 常数下标热路径，负下标语义待定（Koala_TODO §11）。
- Set 无专属指令：无下标语法，add/remove 走方法调用，`in` 由 `OP_CONTAINS` 覆盖。
- `OP_LIST_PUSH` / `OP_LIST_POP` 是 list 的 push/pop 方法内置（intrinsic 化路径，Koala_TODO §9），与协议指令族正交。
- 实现进度：7 条全链路完成（SEQ_GET / GET_IMM / SET / SET_IMM / LEN / CONTAINS / SEQ_GET_SLICE），其余 5 条待补（SEQ_SET_SLICE / MAP_GET / MAP_SET / LIST_PUSH / LIST_POP，Koala_TODO §12）。

### 8.4 类型清单

| 类型 | 要点 |
|------|------|
| `str` | 字符串，53 方法（切片、分割、大小写、padding、判定族、`to_int` / `to_float` 族、`format`、`join`、`view`）；`str(obj)` 接受 `any` 经 `__str__()` 做通用字符串转换；`iter` / `reversed` 返回 `Iterator[str]` |
| `bytes` | **固定长度可读写字节数组**（类似 C `uint8_t[N]`、Rust `[u8; N]`、Go `[N]byte`；大小构造时确定，内容可写），27 方法（`copy` / `fill` / `zero` / `view` / `replace` / `split` 等位置式写族）+ `iter` / `reversed` |
| `Buffer` | 可变字节缓冲，append 式写族（`write` / `write_str` / `write_byte`，`to_str` / `to_bytes` 导出） |
| `list` | 动态数组（泛型擦除，TValue 打包存储；显式 `list[int64]` 等拼写经 `@specialized` 映射到密集类，见 §7.4） |
| `int64list` / `float64list` / `boollist` | 密集容器三件套（§7.4）：裸 int64 / 裸 double / 位压缩 bool，普通一等类 |
| `dict` | **插入序**哈希映射；Python 便利方法 + Rust 位置族（pop_first / peek_last）+ Java remove 命名 |
| `hashset` / `SortedSet` | 集合代数（`hashset` 哈希集；`SortedSet` 按 `Comparable` 有序，平衡树） |
| `tuple` | 不可变元组（`tuple[infer T]` 支持元素类型推导） |
| `range` | 区间 `Sequence[int]`（编译器将 `range(5)` 补全为 `range(0, 5)`） |
| `slice` | 切片（边界由编译器补全为具体 int，统一用 `end` 表排他上界） |
| `type` | 运行时反射：`name()` / `methods()` / `lro()`（`typeof(x)` 的产物） |
| `StrIter` / `StrRevIter` / `BytesIter` / `BytesRevIter` / `FrozenBytesIter` / `FrozenBytesRevIter` | str / bytes / frozenbytes 的 `iter` / `reversed` 产物，纯 Koala 具体迭代器类 |

dict / hashset / SortedSet 当前为**声明先行**（方法 @native 空体、运行时实现欠账，清单见 Koala_TODO §16）。

bytes / Buffer 的二进制编解码职责已**剥离至官方库 encoding**，本体只保留序列语义。原 `ByteBuf` 已更名 `Buffer` 并收缩为纯 append 式缓冲（不再声明 `MutableSequence[uint8]`）。

**bytes 语义说明**：Koala `bytes` 是固定长度、可读写的字节数组，与 C/Rust/Go 的定长字节数组语义一致。不可变字节序列（对应 Python `bytes`）由内置类型 `frozenbytes` 提供。

`frozenbytes` 与 `bytes` 是**两个独立类型**，不是同一对象的两种模式：各自有 C 侧实现（`bytesobj.c` / `frozenbytesobj.c`）与方法表，`frozenbytes` 的每个参数与返回值都是 `frozenbytes`，不接受也不产出 `bytes`。它没有任何原地写入操作（`__setitem__` / `__setslice__` / `fill` / `zero` / `copy` / `copy_str` 均不存在，误用是编译期 "not found in instance of class" 而非运行期 panic）。因为内容永不可变，切片与 `view` 可以是零拷贝视图而无别名写入风险，内容哈希也始终有效，故可作 dict 键 / hashset 元素。

**`std/collections/` 包**（需 import，包别名 `co`）：

| 分类 | 类型 | 要点 |
|------|------|------|
| 有序结构 | `SortedSet` / `SortedDict` | 平衡树，按 `Comparable` 排序 |
| 不可变结构 | `FrozenSet` / `FrozenDict` / `FrozenList` | 只实现只读 trait（`Set` / `Map` / `Sequence`），可哈希能力待 C 侧实现内容语义（不可变字节序列不在此包，见内置 `frozenbytes`） |
| 链式队列 | `LinkedList` | C 原生侵入式双向链表（哨兵 + 缓存长度）：`MutableSequence` 全套 + `push/pop/peek_front/back`；**不支持切片**（不实现 `__getslice__`，`ll[a:b]` 编译期报错，改用 `iter()` / `extend`）；`LinkedListIter` / `LinkedListRevIter` 为 C 原生迭代器（游标持节点，整趟 O(n)），结构性修改后再迭代会 panic；`fmt` 与 `Stack` 一致（超过 10 个元素只打印首 4 + `...` + 尾 4）。因 `for` 对 `Sequence` 走下标 fast-path（§8.5），大表遍历请写 `for v in ll.iter()` |
| 链式队列 | `Deque` | 声明先行（实现欠账，见 Koala_TODO §16） |
| 队列 | `Queue` / `Stack` | 不实现 trait，只有 `push/pop/peek/len/empty/clear/fmt`。`Queue` 为 FIFO：C 原生 `Vector` + 头偏移，`push`/`pop` 摊还 O(1)（死槽攒够后一次 memmove 压缩），空队列 `pop`/`peek` 报 `pop from empty queue` / `peek from empty queue`；`fmt` 与 `Stack` 一致（超过 10 个元素只打印首 4 + `...` + 尾 4） |
| 优先队列 | `Heap[T : Comparable]` | 待新增，不实现 trait |

### 8.5 迭代

**`Iterator[T]` 协议**（2026-09-13 迭代器重构）——前进-only 遍历状态机，不回退、不分配，提供两套互补访问模式（Option 式 `next()` 与 check-then-act `has_next()` + `next_strict()`）：

| 方法 | 签名 | 语义 |
|------|------|------|
| `has_next()` | `bool` | 是否还有元素；调用 `next_strict()` 前必须先检查 |
| `next_strict()` | `T` | 取下一元素；**耗尽即 panic**，永不返回 nil（前置：`has_next()` 为 true） |
| `next()` | `T?` | Option 式安全接口；**耗尽返回 nil、永不 panic**（`while let v = it.next()`；T 本身可空时慎用 while let，nil 元素会提前终止循环） |

`Iterable[T]` 唯一入口 `iter(step = 1) Iterator[T]`（普通方法，非 dunder；`step` 为每次前进的元素数）。

**`for v in x` 的可迭代类型解析——按优先级顺序匹配**：`x` 语义上允许 `Sequence[T]` / `Iterator[T]` / `Iterable[T]` 三种类型；三者不是“只能取其一”，而是**按固定优先级顺序匹配，命中即短路**：

1. **先看是否 `Sequence[T]`（最高优先级）**：尽管 `Sequence[T] : Iterable[T]`，`for` 对 Sequence 做**特殊支持**——走 `len` + 下标 `get` fast-path，**不创建 iterator**、不退回 iter 协议。
2. **否则若为 `Iterator[T]`**：直接以 `has_next()` + `next_strict()` 驱动循环体（故 `for x in l.reversed() {}` 可用——方法返回裸 `Iterator[T]` 即可直接进 for）。
3. **否则若为 `Iterable[T]`（兜底）**：先调用 `iter()` 得到 `Iterator[T]`，再按第 2 条的 iterator 协议驱动。

**排序依据**：优先级 2 先于 3——若对象同时是 `Iterator` 与 `Iterable`（其 `iter()` 按惯例返回自身），直接走 iterator 协议，省掉一次 `iter()` 自调用。三层整体按“`for` 需现场构造的机制由少到多”排序：Sequence 零 iterator → Iterator 零 `iter()` → Iterable 需 `iter()`。

`for` 支持元组解包（`for i, c in ...`）。**Multi-value unpacking and the `_` placeholder (decided 2026-10-27)**:

- **Two equivalent forms**: `for (k, v) in m` and `for k, v in m` (parentheses optional, as in Python). The element type must be a tuple with as many fields as there are variables, and names must be distinct (`for (x, x) in ...` reports `duplicate loop variable`); all checked at compile time.
- **irgen lowering**: on both the Sequence and the Iterator path, each iteration fetches the whole tuple element once (`seq.get` or `next_strict`), then writes each field into its variable with `seq.get elem, i` (`build_loop_vars_unpack()`). The element type is recorded in `ForStmt.elem_ts`.
- **`_` placeholder**: binding positions only (`for _ in range(n)`, `for (_, v) in m`), and may repeat. No symbol is created (`-1` in `sym_ids` keeps the field positions), and a skipped field is never read. On the range path `for _` still gets a hidden `range.cur` counter; on the Iterator path a single `_` still calls `next_strict()` to advance the iterator. `let _ = expr` is not supported (an expression statement already discards the value).
- **No type annotations on loop variables**: `for (k str, v int) in m` was removed from the grammar. The types always come from the iterable, so an annotation could only repeat or contradict them; this follows Python / Go / Rust.
- **Not supported yet**: nested destructuring (`for (i, (k, v)) in ...`).
- **内建容器原生展开**：for 对 range / tuple / list / dict / bytes 等内建类型做原生展开——尤其 `range` 循环**不创建 range 对象、不走 iterator 协议**，编译器直接生成循环体，热路径零分配零分发。
- **顶层组合子现状**：`enumerate` / `zip` 已从 `__builtin__.kl` 移入 `zip.kl`，为**注释态路线图**（设计归为 class / type，见 §8.8 ③）；`filter` / `map` / `reduce` 同为注释态路线图，设计上应为 `Iterable` 的普通方法（`items.map(f)` / `items.filter(pred)`，见 §8.8 ⑤）。
- **聚合 / 排序待定**：`sum` / `sorted` / `any` / `all` 有 top-level 表达价值但 API 未定（见 §8.8 ④）；`any` / `all` 另依赖 truthiness 机制（若引入 Truthiness trait 可重开，Koala_TODO §10）。`min` / `max` 已实现为泛型函数 `min[T: Comparable]` / `max[T: Comparable]`，`@specialized(int, uint, float)` 生成单态（见 §7.4）。
- view 语义只用于固定长度类型，动态容器用 copy。

### 8.6 包编程规范

- **简单包用单文件**：包内容简单时，一个 `xxx.kl` 文件即可表示（如 `pretty.kl`）。
- **复杂包用目录**：目录名即包名（如 `io/`、`fs/`、`builtin/`），内部结构遵循两条规则：
  - `__<包名>__.kl` 为模块入口，**只放** `link` 语句、全局变量和顶层函数定义，**不放** class / trait 定义。
  - 每个 class / trait 建议单独定义在一个 `xxx.kl` 中，一个类型一个文件（如 `str.kl`、`reader.kl`、`any.kl`）。
- 效果：看文件名即知内容——"没有隐藏"在文件组织层面的投影。

### 8.7 文档注释规范（Rust 风格）

Koala 的文档注释借鉴 [rustdoc book](https://doc.rust-lang.org/rustdoc/how-to-write-documentation.html) 和 [Rust API Guidelines](https://rust-lang.github.io/api-guidelines/documentation.html) 的内容组织与 API 契约写法。章节名称使用纯文本，不使用 `#` 前缀。文档说明 API 的用途、契约和用法，不重复签名中已经清楚表达的信息。

**语法与覆盖范围**

- 使用 `///` 编写声明的文档注释；使用 `//` 编写实现说明，使用 `/* ... */` 编写普通块注释。
- 文档注释紧邻其描述的声明，二者之间允许出现注解行，包括带参数的注解。源码中的实际空行会中断绑定；空的 `///` 行用于分隔文档段落。
- 延续 Koala 的覆盖规则：顶层及成员中的 class / trait / function 声明，无论公开还是私有，都应编写文档。未编写文档的声明仍以签名形式出现在生成的 API 参考中。
- 本规范采用 Rust 的文档风格，不额外引入语言特性：不引入 `//!`、文档属性或 Rust 专用的 doctest 指令。

**内容组织**

1. 以简洁的摘要开头，并以句号结尾。函数描述行为（如 `Returns`、`Reads`、`Appends`）；类型描述其抽象；字段描述其表示的值。
2. 随后说明正确使用 API 所需的细节：参数含义、返回结果语义、边界条件、状态变化及相关保证。
3. 提供有实际意义的示例。公开 API 应在本处给出适用示例，或引用共用示例；避免仅重复签名的示例。
4. 仅在适用时增加专门章节，不要求简单操作套用冗长模板。

首段作为索引和概览中的摘要。在正文中直接引用参数名解释语义，不机械重复参数类型，也不要求每个函数都设置独立的参数和返回值章节。

**Markdown 与章节**

文档正文使用 CommonMark 风格的段落、列表、链接、行内代码和围栏代码块。段落内部的源码折行不等于新段落；具有 Markdown 结构含义的行必须保留原有结构。

章节名称单独占一行，使用纯文本，不添加 `#` 前缀或冒号。章节名称与正文之间使用空的 `///` 行分隔。例如，`# Arguments` 改为 `Arguments`，`# Returns` 改为 `Returns`，`#Notes` 改为 `Notes`。只删除章节名称前的标记，不改动示例代码或普通正文中的 `#`。

| 章节名称 | 内容 |
|----------|------|
| `Arguments` | 必要的参数说明；不重复签名中已明确的信息 |
| `Returns` | 必要的返回结果说明，包括特殊结果的含义 |
| `Examples` | 实际用法，包括必要的准备代码或明确说明的前提条件 |
| `Errors` | 统一说明操作失败的条件及其实际表示方式，包括触发 panic 的条件、对 trait 实现的要求，以及 API 提供的可恢复失败通道 |
| `Notes` | 有助于正确使用 API 的补充说明 |

`Preconditions`、`Complexity` 等描述性章节名称同样使用纯文本，仅在有助于说明 API 时使用。不设置需要特殊解析的封闭标签集合，不使用 `Example:`、`PRECONDITION:` 等冒号标签。章节按需编写，不要求每个函数都包含上述全部章节。

Koala 示例使用标记为 `kl` 的围栏代码块。标识符、参数名、类型和表达式使用反引号包裹。相关 API 使用 Markdown 链接，成员使用 `Iterator.next_strict` 这样的限定名称。

**契约要求**

- 适用时，在 `Errors` 章节统一说明 panic 条件与其他失败情况；明确说明 `nil`、`-1` 等特殊结果的含义。正常的缺失结果或迭代器耗尽不应一概归为错误。
- 区分严格操作、返回可选值的操作和 `_or(default)` 变体。
- API 定义了范围或特殊边界时，说明半开区间 `[start, end)` 及 `end = -1` 等约定。
- 说明修改行为、复制与共享的区别、view 的有效性、顺序及相关复杂度保证。
- trait 文档定义共同契约。具体实现提供可独立理解的摘要，并补充类型特有的行为，不得与共同契约矛盾。
- 示例使用 Koala 语法和真实 API。magic 方法通过其支持的语言语法演示，不使用被禁止的显式调用。
- 文档不得编造行为，也不得将已注释停用的声明描述为可用 API。语义不确定时，先确认语义，再改写说明。
- `Errors` 不意味着为 Koala 引入 Rust 的 `Result` 模型。同样，Rust 针对 unsafe API 的 Safety 章节，也不是普通 Koala API 的必填章节。

**示例**

以下展示 `Iterator[T]` 中一个方法的文档注释：

````kl
/// Returns the next element and advances the iterator.
///
/// Check `has_next()` before calling this method.
///
/// Errors
///
/// Panic if the iterator is exhausted.
///
/// Examples
///
/// Given an iterator `it`:
///
/// ```kl
/// while it.has_next() {
///     print(it.next_strict())
/// }
/// ```
func next_strict() T
````

**工具支持边界**

`tools/kl-doc.py` 负责文档提取。其目标行为是保留 Markdown 结构和文档与声明的绑定关系，包括静态方法及带参数的注解。工具现有的自定义标签渲染和声明识别逻辑需要适配本规范。更新规范不代表提取工具已完成适配，也不代表已经支持自动执行文档示例。

### 8.8 与 Python 内置函数 / 类对照

以 Python `builtins` 为基准逐项比对，标注 Koala 现状与决策。

**预加载包 / top-level prelude（关键概念）**：顶层作用域名字的来源不是“builtin”这一特殊命名空间，而是预加载包（preloaded packages / top-level prelude）：启动标准库环境时，`builtin`、`print`、`open` 这几个 package 一起加载，并把它们的**公开声明**放入用户模块的 top-level scope。所以用户看到的是：

```kl
print("hello")

let f = open("test.txt")

let n = items.len()   // 长度只有方法形态，无顶层 len
```

**Top-level function 分类原则**：top-level function 必须是**有独立函数体的真·普通函数**（含 `@native`——C 实现的普通函数，**不是 magic**），按“是否有独立价值”逐项裁定。**不设“top-level → 方法”的无损别名层**：Koala 是静态语言，`x.len()` 编译期即按静态类型 / trait bound 解析，再造运行时别名只是隐藏改写（§3.1）。现状（2026-10-02 核实）：`len` / `hash` 的 top-level 形态**已删除**，编译器 magic / `@intrinsic` top-level 归零——`x.len()` / `x.hash()` 是普通方法调用，直落 resolved call（如 `call @list:len`）；`OP_HASH` 退役，`OP_LEN` 仅保留为 for-each Sequence 快速路径的内部指令；`iter[T]` / `next[T]` 是有独立函数体的真·泛型 top-level 组合子（`iter(x)` ≡ `x.iter()`、`next(it)` ≡ `it.next()`，服务 `while let v = next(it)` 惯用法，test-run/test_for_generic.kl 守护）；`reversed` 仍只有方法形态。

**① 现状（2026-10-02 最终裁定：len / hash 顶层形态删除，编译器 magic 归零）**

`len(obj any)` / `hash(obj any)` 已从 `__builtin__.kl` **删除**。裁定依据：IR 实证 `lst.len()` 编译为直接 resolved call（`call @list:len`），专属指令并无性能收益；top-level 别名只是隐藏改写（§3.1）。`OP_HASH` 随之退役（零引用）；`OP_LEN` 保留为 for-each Sequence 快速路径的内部取长指令（irgen → `klr_build_seq_len`，tuple 走编译期常量长度），不再由任何用户调用形态发射。`iter[T](obj Iterable[T])` / `next[T](it Iterator[T])` 是纯 Koala 真·泛型函数（一行转发体），为 `while let v = next(it)` 提供函数式组合子。`reversed` 无 top-level 形态——只有 `x.reversed()` 方法。

**② 已确定 · 普通 top-level functions**（真函数，含 `@native` C 实现；非 mapping、非 magic）

| 函数 | 独立价值 |
|------|----------|
| `abs(x)` | 高频数学操作，`abs(x)` 比 `x.abs()` 自然 |
| `format(value, spec)` | 通用格式化，不应要求用户知道具体类型的方法 |
| `max(...)` / `min(...)` | 对多个值 / 序列做选择的通用操作，非某对象的 property |
| `pow(x, y)` | 数学二元操作，top-level 表达自然 |
| `print(...)` | 语言级 I/O，无合理 receiver |
| `typeof(x)` | 类型查询，`@native` 普通函数（非 magic） |

> `str(x)` 不在此列——它是 `str` 类的**构造器**，见 ⑦。

**③ 保留能力，但归为 class / type**（非 builtin function）

| 名称 | 说明 |
|------|------|
| `enumerate` | `enumerate(xs)` 构造形式自然，但语义是**创建带状态的迭代对象**——调用类型 / 构造器，而非 builtin function |
| `zip` | `zip(a, b)` 本质是创建组合迭代器 / iterable，同理归 class / type |

**④ 待定**（有 top-level 表达价值，但 API 未定）

| 函数 | 未决问题 |
|------|----------|
| `all(items)` / `any(items)` | 泛型约束；predicate result 类型；空 iterable 语义；是否只接受 `Iterable[bool]`；是否需要 predicate 版本 |
| `sum(Iterable[T])` | T 是否须支持 `+`；是否需 zero / identity；整数 / 浮点 / Decimal 处理；空序列返回；是否允许初始值 |
| `sorted` | 返回 `Array[T]` 还是 `Sequence[T]`；输入 `Iterable[T]` 还是 `Sequence[T]`；比较协议；是否支持 key / comparator；稳定性；排序方向 |

**⑤ 不需要 top-level function**（若存在，应为普通 method）

| 函数 | 说明 |
|------|------|
| `map` / `filter` | 若 `Iterable` 提供 `items.map(f)` / `items.filter(pred)`，则 top-level `map(f, items)` / `filter(pred, items)` 无足够额外价值 |

**⑥ 明确抛弃**（不作为 top-level builtin）

`ascii`、`bool`、`breakpoint`、`callable`、`classmethod`、`compile`、`complex`、`delattr`、`dir`、`eval`、`exec`、`getattr`、`globals`、`hasattr`、`help`、`id`、`input`、`isinstance`、`issubclass`、`locals`、`memoryview`、`object`、`repr`、`setattr`、`staticmethod`、`super`、`type`、`vars`。

- `repr` **坚决不要**：不区分 repr / str，`__str__()` 统一承担。
- 反射 / 运行时编译族（`globals` / `locals` / `dir` / `vars` / `isinstance` / `issubclass` / `hasattr` / `getattr` / `setattr` / `delattr` / `exec` / `eval` / `compile`）一律不作为 top-level builtin。
- 若干有 Koala 语言级 / 命名空间替代（非 top-level builtin）：`type` → `typeof`；`classmethod` / `staticmethod` → `static` 关键字；`object` → `any` trait（拆解为 any + 三契约）；`open` → 实现归 fs 包，top-level 入口由 prelude 包转发（§8.12）；`super` → 无需显式父类调用语法；`property` → `pub let` / `pub func`；`memoryview` → view 只用于定长类型、动态容器用 copy。

**⑦ 类 / 构造器 / 方法对照**（保留）

| Python | Koala | 备注 |
|--------|-------|------|
| `range()` | `range` 类 | 编译器补全 |
| `str()` | `str` 类 | 构造器：Koala 无 `new`，`str(x)` 即 new 字符串对象，转换经 `__str__` |
| `slice()` | `slice` 类 | 编译器补全 |
| `set()` | `hashset` / `TreeSet` | — |
| `list()` | `list(args ...T)` | 变长参数构造，不支持 `list(iterable)` 形式 |
| `dict()` | `dict()` | — |
| `tuple()` | `tuple(args ...T)` | — |
| `bytearray()` | `ByteBuf` | 可变字节缓冲 |
| `int(x)` | `str.to_int()` / `float64.to_int()` | 方法而非构造器 |
| `float(x)` | `str.to_float()` / `int64.to_float()` | 方法而非构造器 |
| `round()` | `float64.round()` | 方法而非顶层函数 |
| `Exception` 体系 | 单一 `Exception` | panic 不可捕获，无需层级 |
| `frozenset()` | 无 | 无 hashable 容器需求 |

**⑧ 其他未决**（本轮分类未提及，维持现状）

| 项目 | 现状 |
|------|------|
| `hex()` / `oct()` / `bin()` | 整数进制格式化，规划中 |
| `divmod()` | 返回 (商, 余) 元组，未定 |
| `reduce()` | 累积归约，未定（`iterator.kl` 中曾加后被作者注释，仅路线图） |
| `chr()` / `ord()` | 字符 ↔ code point 互转，未定 |
| `bytes()` | 不可变字节构造，`bytes` 类尚无通用构造器 |
| `aiter()` / `anext()` | 异步迭代协议，Koala 暂无 async 迭代 |
| `__import__()` | 动态导入，未定 |

### 8.9 IO 流库（std/io）

**纯 Koala 包**：整个 io 零 `@native`——协议与适配器全部写在 Koala 层；`fs.File`、`os.PipeReader` / `os.PipeWriter` 等 C 实现类型以 trait 实现者身份插入同一协议层，进程与文件 I/O 因此与 io 完全解耦。

四个抽象 trait（无默认方法体）：

| Trait | 方法 | 契约 |
|-------|------|------|
| `Reader` | `read(bs bytes) int` | `0 ≤ n ≤ len(bs)`；0 表 EOF；短读 ≠ EOF；关闭后 read → panic |
| `Writer` | `write(bs bytes) int`、`write_str(s str) int`、`flush()` | 返回写入字节数 |
| `Seeker` | `seek(offset int, whence int) int`、`tell() int` | whence 用 `SEEK_SET / SEEK_CUR / SEEK_END`（包入口常量） |
| `Closable` | `close()` | close 幂等；关闭后 I/O → panic |

内存流：`BytesIO`（**定容**，`from_bytes` / `from_str` 静态构造，写超容量 panic）、`StringIO`（只读，字节级 UTF-8 定位）。

缓冲层：`BufReader`（`peek` / `discard` / `fill` / `read_until` / `read_line` / `read_byte`，及四个流迭代器工厂 `split` / `split_with` / `lines` / `words`）、`BufWriter`（大块写绕过缓冲；`flush` 级联 inner）。

流迭代器（均为 `Iterator`，`for` 直接可用）：`Splitter`（单字节定界）、`SplitterWith`（多字节分隔，可跨 refill）、`Lines`（剥 `\n` 与 `\r\n`）、`Words`（空白分词）。

### 8.10 文件与路径（std/fs）

- 模块函数族（`@native`）：`open`（`Path | str | int` fd，模式 `r w x a r+ w+ x+ a+`，失败返回 `nil`）、`read_bytes` / `write_bytes` / `write_str`、`exists` / `is_file` / `is_dir` / `size` / `remove` / `mkdir(parents)` / `rmdir` / `list_dir`。
- `File : io.Reader & io.Writer & io.Seeker & io.Closable`——fd 包装（`sys.stdin/stdout/stderr` 即 `fs.open(0/1/2)!`）。
- `Path : Equatable[Path] & ToString`——纯路径代数：`name` / `ext` / `stem` / `parent` / `is_absolute` / `normalize` / `absolute` / `to_str`，连接用 `cat`。

### 8.11 进程、时间与运行环境（std/os / std/time / std/sys）

- **os**：环境变量 `getenv` / `setenv` / `unsetenv`（C 实现）；`system` / `run` + `Process`（`stdin` / `stdout` / `stderr` / `pid` / `wait` / `kill`）+ `PipeReader` / `PipeWriter`——进程 I/O 全部落在 io trait 上，与 fs 解耦（声明已并入构建；native 实现欠账见 Koala_TODO §16）。
- **time**：`now` / `monotonic` / `sleep` / `sleep_until` / `unix_secs` / `unix_nanos`；`Instant`（epoch_ns + 时钟域，跨时钟域运算 / 比较 panic）、`Duration`（`from_secs` / `from_millis` / `from_micros` / `from_nanos`、算术、`__str__` 自适应单位）。
- **sys**：缓冲标准流 `stdin` / `stdout` / `stderr`（`fs.open(0/1/2)!` 之上包 `BufReader` / `BufWriter`）、`args()`、`version`、模块搜索 `path`（`KOALA_PATH` 种子）、`exit(code = 0)`——立即终止进程，不返回、不 flush Koala 层缓冲（`print` 自带 flush 不受影响；`BufWriter` 需调用前显式 `flush()`）；学 Python `sys.exit` 的归属位置，但语义是立即终止而非抛可捕获异常。

### 8.12 top-level prelude 包（std/prelude）

§8.8 的 prelude 概念落地为独立 package：`__prelude__.kl`（仅 `link`）+ `open.kl`（把 `fs.open` 转发到 top-level）+ `print.kl`（`print` 经私有 native `print_intern` 写 `sys.stdout`（BufWriter）并 flush；另提供 `fprintf(w, fmt, args)` 格式化写 helper）。prelude 是用户模块的隐式依赖，由普通 module loader 加载（§8.1）。

### 8.13 单元测试断言库（std/ut）

纯 Koala（零 native），失败统一 `panic(format(...))`——即 §6 的 traceback + `--test` 非零退出。28 个断言函数分三族：

- 泛型族：`assert` / `assert_true` / `assert_false`、`assert_eq[T : Equatable]` / `assert_ne[T : Equatable[T]]`、`assert_lt / le / gt / ge[T : Comparable]`；
- 具体类型族：`assert_eq_int8 / _uint8 / _int64`、`assert_int_*` / `assert_uint_*` 全序族（跨位宽提升是泛型约束表达不了的，显式重载补齐）；
- 浮点：`assert_float_close(a, b, eps = 1e-9)`。

与 `@test` / `@should_panic` 注解（§11.8）配合，构成 test-ut/ 自验证层。

---

## 9. 官方发布库（libs/koala）

区别于标准库的官方发布库，编码编解码的归属地：

| 模块 | 内容 |
|------|------|
| `encoding/bin` | 52 个函数：be/le 全展开的 u16/u32/u64/i16/i32/i64/f32/f64 读写三族（read_* / write_* / buf_write_*）+ LEB128（read_leb_u64 等，i64 用 zigzag） |
| `base64` | RFC 4648 标准与 URL 变体，encode / decode / encode_url / decode_url |
| `hex` | RFC 4648 §8 十六进制编解码，纯 Koala 实现：encode / encode_upper / encode_byte / decode（decode 严格：不接受空白、`0x` 前缀或分隔符） |
| `pretty` | 美化输出 |

设计取舍：学 Go 的 encoding 分包布局，但拒绝 Go 的格式串 DSL（静态类型下正确取舍）；拒绝 base32/ascii85/pem/asn1/gob（用得少）；hex 已落地为 `hex`。

---

## 10. 性能现状

**解释器裸跑**（JIT 未上线）即取得以下战绩（hyperfine，mean ± σ）：

| 基准 | Koala | Lua | LuaJIT(-joff) | vs Lua | vs LuaJIT |
|------|-------|-----|---------------|--------|-----------|
| sum | **565.6ms** | 1074ms | 956.4ms | 1.90× | **1.69×** |
| loop-sum | 270.5ms | 298.2ms | 247.7ms | 1.10× | 0.92× |
| fib | **2.927s** | 4.208s | 3.242s | 1.44× | **1.11×** |
| ack | 556.8ms | 551.6ms | 385.5ms | 持平 | 0.69× |
| tak | 413.7ms | 581.5ms | 356.1ms | 1.41× | 0.86× |
| shuffle | **140.7ms** | 653.5ms | 461.6ms | **4.64×** | **3.28×** |
| logic_chain | **1.114s** | 1.857s | 1.222s | 1.67× | **1.10×** |
| float_arith | **254.5ms** | 539.5ms | 343.0ms | **2.12×** | **1.35×** |

11 项基准赢 9 项，其中 6 项连 LuaJIT 的解释器内核一起赢。静态类型是未来 JIT 的免费弹药：类型特化、去虚化（intf-table 槽位内联）、越界检查消除无需猜测与守卫——性能天花板在结构上高于动态语言的 JIT。

---

## 11. 编译器与优化器实现

编译器 `koalac` 是一个完整的、LLVM 架构风格的多阶段编译器（C 实现），不是"AST 直出字节码"的脚本编译器。

### 11.1 编译流水线

```
.kl 源码
  → 词法/语法分析（flex + bison）          → AST
  → 符号/类型检查（symbol.c / typespec.c）
  → intf-table 构建                        → trait 分发表
  → IR 生成（irgen.c）                     → KLR IR（类型化、use-def 链、CFG）
  → 泛型特化（@specialized 实例化）
  → 函数内联（inline.c，--inline；koala 默认开启）
  → 优化（opt.c，PassManager）             → 常量/复制传播、CFG 清理、DCE
  → 直接自递归内联（--rsi，可选）→ 再优化
  → 循环展开（--unroll，可选）             → 再优化
  → SSA 构造 → SCCP → SSA 析构（phi 合并） → SSA 级优化
  → 指令选择（isel.c）                     → 类型特化操作码（reg-reg / reg-imm 双形态）
  → 线性扫描寄存器分配（liveness.c 活跃区间 + lsra.c 分配，LIR）
  → 代码生成（cgen.c）
  → .klc 产出（write_klc.c；read_klc.c 反向加载）
```

每个阶段可用命令行独立开关启用（--irgen / --ssa / --inline / --opt / --rsi / --unroll / --isel / --lsra / --cgen；`koala` 默认开启普通内联，`++ --no-inline` 关闭），并提供逐级 dump（no-opt-ir / inline-ir / rsi-ir / ssa / ir / domtree / unroll-ir / lir / vreg / code / itable）——与"无隐藏特性"原则一脉相承：**编译器的每一步中间产物都可观察**。

### 11.2 IR 设计（KLR）

- 每个值携带 TypeSpec 类型、use/def 双链、虚拟寄存器号、源码位置（诊断回溯）。
- 基本块 + 边构成 CFG，函数级独立优化。
- 值种类覆盖常量、全局、函数、块、参数、指令、类、字段、trait、intf、外部模块符号（FFI 对接）。

### 11.3 优化器

- **PassManager 框架**：pass 可嵌套成组（嵌套 PM 作为一个 pass），不动点迭代直至无变化。
- **经典优化全家桶**：
  - 常量与复制传播（const-copy-prop）——同一条 pass 顺带完成常量 cast 的合法性校验（§5.1）
  - CFG 优化组：删除仅跳转块、分支折叠、删除无用块、块合并；**常量 if 折叠**（`let a=10; if a>5` 直落 then 分支）、**跳转线程化**（嵌套 if 合并为链式条件跳转 `jmp_int_le_imm`）、**RPO 块布局**（逆后序排布减少跳转）、**双非折叠**（`!(cmp)` 翻转比较算子、`!!`/`!!!` 链按奇偶归约，不生成 `lnot`；仅对比较链生效，普通 bool 取反仍出 `lnot`）
  - 死代码消除（DCE）
  - **SSA 构造 + SCCP**（稀疏条件常量传播：TOP/常量/BOTTOM 三值格 + meet 运算 + 双 worklist，教科书级实现）+ SSA 析构（phi 合并）
- **指令选择**：表驱动规则把泛型二元运算（OP_BINARY_*）降级为类型特化操作码（OP_INT_ADD / OP_UINT_DIV …），并支持 reg-imm 立即数形态与交换律换序——与 CPython 3.11 特化自适应解释器殊途同归，而 Koala 在编译期一次完成。变量 cast 在此降级为 OP_INT_CAST / OP_FLOAT_CAST / OP_FLOAT_TO_INT / OP_INT_TO_FLOAT，目标类型与 trap/wrap 模式一起编码进 cast_flag（§5.1）。
- **函数内联**（koalac `--inline`；`koala` 默认传入，`koala x.kl ++ --no-inline` 关闭，见 `Koala_TODO.md` §98）：在泛型特化之后、优化之前运行（`src/klr/opt/inline.c`），`--dump=inline-ir` 输出内联后的 IR，可与 `--dump=no-opt-ir` 对比。
- **直接自递归内联**（`--rsi`，默认关闭）：首次 opt 后展开当前模块的直接自调用，再重跑 opt；不展开互递归。独立成本模型 `src/klr/opt/inline_cost.c` 借鉴 GCC 的递归深度、体积和概率参数，但阈值按 Koala 调整：最多 8 层，每层预估函数总量不超过 4096 个 KLR 指令单位和 1024 个基本块；这不是 GCC 伪指令或机器码字节数。没有 profile 时，每个到达调用点必须经过的二选一分支按 50% 估计，汇合路径不重复折半；嵌套副本的概率相乘，概率不超过 0.5% 的调用点不展开。这只是静态近似，不模拟循环次数或 GCC 的全部启发式；例如 fib 两个自调用各估为 50%，当前展开七层。原函数限于有返回值、至多 16 个基本块、32 条指令和两个自调用；跳过可变参数、开放泛型、参数被写、PHI 和不支持的终止指令。启用尾调用优化时，含尾调用的函数优先保留尾调用，不做递归内联。`--dump=rsi-ir` 输出被修改函数在再次优化前的 IR。依赖 opt；opt 与 ssa 互斥，同时指定 `--ssa` 与 `--opt` 或 `-g` 会报错退出，与顺序无关；`koala -O` 传给 koalac 的是 `--ssa`，此时本 pass 会警告并被跳过（`--debug` 下 `-O` 被忽略、退回传统 opt，不受影响）。内联可能改变真实栈帧数和栈溢出阈值。
- **支配树**（`src/klr/domtree.c`，基于 `src/common/dominance.c` 的 Cooper–Harvey–Kennedy 2001 算法）：只依赖 CFG，非 SSA 和 SSA IR 都能用；节点为 start、`bb_list` 中的块和 end。提供 `klr_idom` / `klr_dominates`（O(1)）/ `klr_is_back_edge`，以及支配边界；`klr_func_build_domtree` 把结果存入 `KlrFunc.domtree` 并累加 `KlrFunc.domtree_times`，`--dump=domtree` 在每次建树时打印（支配树、支配边界和回边），头部带 `(Iter N)` 迭代号，同一函数最后一次即最终树；它只打印、不触发建树，需要 `--unroll`（或 SSA 路径的 licm / unroll）等会建树的开关才有输出。供后续循环识别、循环展开、递归内联与 GVN 使用（见 `Koala_TODO.md` §103）。
- **循环完全展开**（koalac / `koala` 的 `--unroll`，默认关闭，需要 `--opt`；`src/klr/opt/unroll.c`）：在优化之后，用支配树找最内层自然循环，识别常量初值、常量步长、与常量比较退出的计数循环，模拟出头块进入次数 K（<= 16，总指令数 <= 256），剥离 K 份副本（保留每份的出口，计数器的读换成每趟的常量），再重跑优化折叠掉残留循环；嵌套循环逐轮由内向外展开。不满足完全展开条件时（上界是不变的 local / 参数，或趟数 > 16），按因子 4 部分展开：`unroll-cond` 判断剩余趟数至少为 4 时执行 4 份去掉中间退出测试的副本，否则由原循环处理余数；非常量上界先由 `unroll-guard` 检查 `L - delta` 不溢出。`--dump=unroll-ir` 输出展开后的 IR（见 `Koala_TODO.md` §103.4）。
  - **范围**：只内联**当前模块**内只有一个基本块的函数、方法、静态方法（典型是 class 的 get/set），不涉及外模块；指令数有上限，含变长参数、被写的参数（尾调用）、`unreachable` 的函数不内联。
  - **泛型**：仅支持泛型类的方法且接收者类型实参已确定（如 `Box[int]`），方法体限于字段读写 / local / move / ret（扩展见 TODO §97）。
  - **函数值调用**：`call %v` 中 `%v` 是只定义一次、值为本模块函数的 `let` 变量（`let f = add`、无捕获闭包 `let h = { |x int| x * 2 }`）时，解析出 callee 后同样内联；`var` 变量、函数参数仍为 call（TODO §99）。
  - **native 规则**：只看注解与有无实现，不看函数体里有什么指令——`@native` 有 koala 实现的可以内联；`@native` 无实现、`@intrinsic`（只能无实现）必须 call。
  - **常量语义（同 Go）**：源码里的常量（字面量 / `const` / `let`）溢出、非法移位、除以 0 一律编译报错，与 trap/wrap 模式无关（§5.1）；内联进来的参数是**变量**，即使内联后成了常量，也不在编译期报错、不折叠，留到运行期按 `--int-trap` 的 trap/wrap 处理或抛异常（如 `division by zero`）。实现上内联克隆的指令带 `KLR_INSN_FLAGS_INLINED`，const-copy-prop 遇到它跳过报错，isel 把常量物化为寄存器走运行期检查。
  - **不改变语义**：被内联调用里的 `new` 即使结果没被使用也保留（构造有副作用），并照常分配寄存器。
  - **traceback**：被内联的指令保留原位置并记录内联调用点链（klc 末尾 `ITEM_INLINE_SITE` / `ITEM_INLINE_PC`），运行期 `trace_here` 展开成多帧，与不内联一致（含嵌套内联、`--strip-lineinfo`；TODO §95）。
  - **已知限制**：多基本块函数不内联（TODO §96）。
- **寄存器分配**：线性扫描（LSRA，非 SSA 路径，见 `Koala_TODO.md` §105）。
  - **活跃区间**（`src/parser/backend/liveness.c`）：按块做后向数据流求 live-in / live-out，再逆序把每个值切成若干段 `[start, end)`；段之间的“洞”（如 if 的另一臂、读完到下次写之间）不占寄存器，回边上的活跃自然得出，不需要循环拉伸。
  - **分配**（`src/parser/backend/lsra.c`）：按起点扫描，active 用最小堆按终点释放，inactive（在洞里）的寄存器只分给与其不相交的区间，不拆分区间，O(N log N)。
  - **合并**：`move` / 无操作 `cast` 的两侧尽量同一寄存器（hint 与 alias 两种，规则 A–D），cgen 不再发出这条指令。
  - **调用参数**：调用实参与结果放在 `nlocals` 之后的固定槽（`max_call_args`），尾调用实参直接写参数槽。
  - **上限**：寄存器操作数是 8 位，`nlocals + max_call_args > 256` 时编译报错，不再断言。
  - **simple regalloc**（`src/parser/backend/simple_reg_alloc.c`）：暂不在构建里，保留给以后不走 opt 的 debug 版本。
- **IR 级另有数招**（均带编译开关与回归测试）：**指令融合**（--fusion，`let c = x<10; if c` 融合为 `jmp_int_lt_imm` 比较跳转合一；c 被多处使用则不融合、物化为 `int.lt_imm`）；**尾调用优化**（--tail-call，尾位置生成 `tail_call` 指令复用当前帧——`sum(100000000, 0)` 深递归不爆栈；被调者不限于自身：同模块函数/方法、导入函数、函数值、trait 方法、native 函数都可以，traceback 在被复用的帧下显示 `(... N tail calls ...)`；JIT 只编译自身尾调用）；**滑动窗口调用**（call 结果直接被消费时省去中间 local，函数头记录 `max_call_args`）；**窥孔优化**（peephole）。

### 11.4 与语言设计的呼应

- **cast 的 trap/wrap 双模式**直接暴露为编译开关（--int-trap / --float-trap），但只作用于运行期 op 路径；常量 cast 由 const-copy-prop 无条件校验，与开关无关（§5.1）。
- **intf-table** 在编译期构建（--dump=itable 可观察），支撑运行时的零查找 trait 分发。
- 类型化 IR 让静态类型的信息一路保留到操作码选择——**这正是未来 JIT 的免费弹药**（类型特化、去虚化在编译期已有先例）。

### 11.5 实现体量

编译器核心约 3.1 万行 C（parser/irgen/opt/backend 合计），含 SCCP、SSA、LSRA 这类通常只出现在 LLVM/专业 JIT 项目中的组件——以个人项目论，这是专业编译器团队级的规格。

### 11.6 测试体系

- **基建**：采用 LLVM 项目的 lit + FileCheck 工业标准（lit.cfg / ShTest / RUN 指令），test/ 下四层共 541 个测试，全部带 `RUN:` 行（2026-11 盘点）。
- **四层金字塔**：
  - `test-kl`（132）——前端语言特性（cast、slice、if-let、static、运算符禁令、`in` 类型检查、诊断定位、`@test` 注解合法性…）
  - `test-ir`（58）——优化器逐 pass 验证（ssa、sccp、isel、lsra、fusion、tailcall…）
  - `test-run`（264）——端到端运行（泛型族、for 三协议、kwargs / callable / static、intf 调用、io、LRO、traceback…）
  - `test-ut`（87）——`@test` + std/ut 断言的标准库自验证层（builtin / io / fs / time 与语言语义：短路求值、泛型类、迭代器尺寸，以及整型八个宽度的提升 / 混算 / 回绕专档）
- **观察面全覆盖**：RUN 行覆盖 no-opt-ir / inline-ir / ssa / ir / lir / vreg / code / itable 全部 8 个 dump 阶段——"无隐藏特性"的工程回响：每个可观察阶段都有断言守护。
- **负向断言文化**：优化器测试大量使用 CHECK-NOT 守护"不过度优化"（如不同常量的 phi 必须保留、死分支常量必须清除），测试的是正确性边界而非仅优化效果——LLVM 测试文化的核心实践。
- **诊断与开关回归**：编译器错误消息有专门的 `2>&1` 回归测试；--int-trap / --float-trap / --fusion / --tail-call 每个编译开关均有对应测试。

### 11.7 VM 指令布局：按执行频率物理排序

`vm_ops.h` 的指令 TARGET 不按语义分组、按频率分层物理排布，源码注释即分层标记：

- **hot**（文件头）：`OP_MOVE` / `OP_LOADK` / `OP_LOAD_INT_IMM`、整数 `ADD`/`SUB`（含 IMM 与 uint 变体）、整数序比较跳转 `OP_JMP_INT_LE/GT/LT/GE`、`OP_RET` 族——寄存器搬运、循环计数算术、循环回边分支。
- **warm**：逻辑分支（EQ/NE、ref-null 判断）、`OP_CALL` / `OP_TAIL_CALL`、字段存取、`OP_NEW`、int 全序比较、位运算与逻辑短路、复杂整数算术（MUL/DIV/MOD）、`OP_NUM_*` 泛型数值、容器协议族（`OP_SEQ_*` / `OP_LEN` / `OP_CONTAINS` / `OP_SEQ_GET_SLICE` 已落地；`OP_MAP_*` / `OP_LIST_PUSH` 落地时按频率归段）、float 基本运算与跳转、intf 构造/上转。
- **cold**（文件尾）：uint 完整族、global 存取、float 复杂族（DIV/MOD/CMP）、misc（NEG/NOT/LOAD_TAG）、类型转换、`OP_NOP`。

同一语义被热度拆开：`OP_INT_ADD` 在 hot 段、`OP_INT_MUL/DIV` 降到 warm、`OP_INT_NEG` 落进 misc——排布依据是 profile 频率，不是指令族谱。收益：handler 代码热段聚拢，提升 icache 命中；computed-goto 跳转表目标地址集中，利于分支预测器与取指预取；源码注释（hot/warm/cold）让分层意图可审计、可重排。

同一纪律推广到运行时分发表：`TypeObject.slots[]` 的 `SlotId` 同样按热度分区（见 §7.3）——指令布局与槽布局共用一条设计原则：**把执行频率最高的入口放进第一条 cache line**。

### 11.8 内建单元测试：@test 注解与 --test 运行器

Koala 把单元测试做进语言与编译器，无需第三方框架：

- **`@test` 注解**标记测试函数，编译器强制四条合法性规则（test-kl/test_annotation_test.kl 守护）：不能有任何参数；名字必须以 `test_` 前缀开头；不能是泛型函数；不能有返回类型。违反任一条都是编译错误，报错信息直指原因。
- **`@should_panic("msg")` 注解**：断言被标注函数以指定消息 panic；省略消息或传入空消息时只检查是否发生 panic——负向测试（预期失败）的执行器支撑（耗尽迭代器、关闭后的流、断言失败等均以此覆盖）。
- **`--test` 运行器**：`koala file.kl --test` 收集并运行所有 @test 函数；测试内 panic 会产生 traceback（§6）并以非零码退出。
- 与 lit/FileCheck 回归测试（§11.6）正交：后者测编译器自身，@test 测用户代码。标准库 `ut` 包（§8.13，28 个断言函数）提供断言辅助；test-ut/ 目录即该体系的标准库自验证层。

---

## 12. 半自动内存管理（Semi-automatic Memory Management）

作者正式公布的内存管理模型，名为**半自动**——确定性释放为主，收集器备而不用：

- **显式 `free`**：程序员可对对象调用，在生命周期已知时主动提前回收。
- **编译器自动插入 free**：生命周期不言自明处由编译器代劳——
  - for 循环内产生的短命临时对象；
  - 变参入参自动装箱成的 tuple 对象，调用结束后自动释放（隐藏分配与隐藏释放**对称配对**，程序员永不需要跟踪）。
- **逃逸分析 + `noesc` 标记**：控制对象的堆逃逸，未逃逸对象免于 GC 管辖。
- **CMS 收集器备而不用**：并发标记清除实现已在仓库中但**未启用**——主通道是确定性释放，GC 作为逃生阀存在，且其状态公开透明。
- **设计动机**：热循环中大量短命对象**当场回收**，不堆积、不停顿——GC 压力在源头溶解。对比 GC 语言热循环里短命对象只能攒够压力再回收并付停顿，Koala 是"平稳低水位"对"锯齿状压力曲线"。
- **坐标系定位**：Rust/C++ 有确定性但仪式重（所有权/析构），Go/Java 零仪式但非确定（STW、堆积），Swift ARC 居中但有引用计数开销与循环问题；Koala 落在**确定性 + 低仪式**的无人区——编译器把 free 插在不需思考的地方，程序员只在想提前回收时出手。
- 与其他机制的咬合：无栈协程的帧是堆上精确对象、生命周期清晰，走半自动通道；shadowstack 兜住 FFI 侧的 C 对象根系。

---

## 13. 未公开 / 进行中

作者确认存在且独一份，细节未完全公开，本文档不做推测：

- **并发**——核心已揭晓：**无栈协程**（编译器状态机变换，非 Go 式有栈协程；GC 使其免除 Rust 式 Pin 仪式），调度与 API 细节待公开
- **JIT**——尚未上线，编译器后端的类型化 IR 已备好弹药

---

## 附录：跨语言定位

| 维度 | Koala 位置 |
|------|-----------|
| 语义直觉 | Python（插入序 dict、dunder、enumerate/zip、便利方法层） |
| 契约机制 | Rust 系（intf-table、trait 约束），无生命周期 / unsafe 负担 |
| 泛型表示 | 擦除兜底 + `@specialized` 手动展开（映射换表示 / 生成换单态，类与函数双声明）：C++ 特化的完整版图、Java 擦除拿不到的出口；无 .NET / Valhalla 运行期泛型机器——生成只是同一份源码按注解再过一遍标准流水线 |
| 错误处理 | C 的返回值 + 极简 panic；拒 Java try-catch、拒 Go defer |
| 工程布局 | 学 Go（encoding 分包），避 Go 之短（cgo、无重载） |
| 对象模型 | 超越 Java（无 Object 神类，根契约零 boilerplate）与 Kotlin（自动遵循免声明） |
| 数值 | trap/wrap 溢出与 Swift `&+` 系、Zig 殊途同归 |
| Null 安全与值表示 | T? 可选 + 分支窄化（Kotlin/Swift 同级）；**零装箱在"普适 any + 泛型"语言中稀缺** |
| 内存管理 | 半自动：free + 编译器自动插入 + noesc，CMS 备而不用；落在"确定性 + 低仪式"无人区 |
| 并发 | 无栈协程（编译器变换，GC 免 Pin），非 Go 有栈路线 |
| FFI | 无 unsafe 双层兑现：类型层编译器桥接 + 内存层 shadowstack 纳管 C 对象 |
| 执行速度 | 解释器越过 Lua 全场、多数越过 LuaJIT(-joff)，JIT 未发力 |

**一句话总结**：Koala 用白板设计的自由，把 Python 的语义、Rust 的契约、C 的错误哲学、半自动的内存管理焊成了零后门、零仪式的整体，并以解释器裸跑的性能数据证明了这条路线的执行力。
