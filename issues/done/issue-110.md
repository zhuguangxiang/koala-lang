# 110. 用户类实例的索引会让编译器 abort

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-31）—— 主体（`x[i]` / `x[i] = v`）与索引复合赋值 `x[i] += v` 均已修

> 来源：`docs/Koala_TODO.md` §42（2026-11-01，to fix）

---

### 详细描述

<details>
<summary><b>🧠 根因</b></summary>

任何定义了 `__getitem__` / `__setitem__` 的用户类实例上的 `x[i]` 与 `x[i] = v` 都会让编译器 abort：`irgen.c:1490: Why goes here?`。

parser 已经解析并检查了这次调用（`parser_expr.c` 的 `parse_index_load()` / `parse_index_store()`），但 `emit_ir_index()`（`irgen.c`）只下降序列（`KLR_SEQ_SET` / `KLR_SLICE_SET`）与 map，其它情况走到 `UNREACHABLE()`。

它也会命中 std 里带 `__getitem__` 的类（`SortedDict`、`LinkedList`、`FrozenBytes`），并挡住 `re.Match` 上的 `m[g]`（[#109](../issue-109.md) 第 3 项）。

</details>

<details>
<summary><b>🔁 失败用例</b></summary>

**读**（`irgen.c:1490: Why goes here?`；期望 `4`）：

```kl
class C {
    pub func __getitem__(i int) int = i * 2
}

func main() {
    let c = C()
    print(c[2])
}
```

**写**（同样 abort；期望 `7`）：

```kl
class G {
    var _c list[int]

    pub func __init__() { _c = [0] }

    pub func __getitem__(i int) int = _c[i]

    pub func __setitem__(i int, v int) { _c[i] = v }
}

func main() {
    let g = G()
    g[0] = 7
    print(g[0])
}
```

**索引上的复合赋值即使在 list 上也失败**，报 `error: cannot resolve expr's type.`（期望 `7`）；类实例上同理：

```kl
func main() {
    let l = [1, 2]
    l[1] += 5
    print(l[1])
}
```

更完整的回归测试（含 union key —— `__getitem__(key int | str)`，用 `is` 窄化 —— 与泛型类 `Box[T]`）已重命名为 `test/test-run/test_class_index.kl`，读 / 写 / union / 泛型场景均通过；`// UNSUPPORTED: true` 标记已于 2027-01-01 去掉，测试重新纳入回归。索引复合赋值 `x[i] += v` 亦已修复（见下）。

</details>

<details>
<summary><b>📝 后续变更（2026-12-27）</b></summary>

主体已修：用户类实例的 `x[i]` / `x[i] = v` 不再 abort（`Why goes here?` 已从源码移除）。`test/test-run/test_class_index.kl` 的读 / 写 / union key 窄化 / 泛型 `Box[T]` 场景全部通过（`0 40 0` / `410` / `1 2 -1` / `boxed`）。

**剩余项已修（2026-12-31）**：索引复合赋值 `x[i] += v` 不再报 `cannot resolve expr's type.`，list / dict / 用户类实例均通过。

</details>

---

### 修复方案

<details>
<summary><b>❌ 已否决的尝试（2026-11-01）</b></summary>

在 `KlrIndexInfo`（`ir.h`）里加第三种索引种类 `KLR_METHOD_SET`，把 `__setitem__` 的 callable 与返回类型带到 `emit_ir_simple_assignment()`，并在 `emit_ir_index()` 里直接调 `__getitem__`。

它通过了上面的测试，但**被回退**：

- `KLR_SEQ_SET` / `KLR_SLICE_SET` 代表真实的 IR 指令；`KLR_METHOD_SET` 不代表任何指令，只是借共享的 IR 结构夹带 irgen 数据。
- 它需要自己复制一份 `emit_ir_call()` 的实参处理（接口上转、trait 约束的类型参数做 cast），却仍漏掉普通方法调用会处理的东西：默认参数、其它模块的类、trait 接收者、继承来的方法。
- 复合赋值（`x[i] += v`）仍不支持。

</details>

<details>
<summary><b>✅ 方案 A（首选）：在 parser 里做语法糖</b></summary>

当下标对象是用户类时，把 `x[i]` 改写成调用 `x.__getitem__(i)`，把 `x[i] = v` 改写成调用语句 `x.__setitem__(i, v)`。

`parse_index_load()` / `parse_index_store()` 已经有方法符号并检查了实参，所以 irgen **无需改动**，方法调用的每一种情形都与今天一致。

`x[i] += v` 后来可以变成 `x.__setitem__(i, x.__getitem__(i) + v)`（`x` 与 `i` 只求值一次）。

</details>

<details>
<summary><b>方案 B（改动更小）：只改 irgen，不动 IR 结构</b></summary>

加载仍保留直接调 `__getitem__`；存储时让 `emit_ir_index()` 只求值 `x` 与 `i`，再由 `emit_ir_simple_assignment()` 用 IndexExpr 的子节点构造 `__setitem__` 调用。

**缺点**：仍会复制调用实参的处理逻辑。

</details>

<details>
<summary><b>🛠 实际修法（2026-12-31，索引复合赋值）</b></summary>

未用语法糖改写，直接在 `LOAD_STORE` 上下文补齐下标的加载 + 存储准备，对象与下标只求值一次：

- `parse_index()`（parser_expr.c）：`LOAD_STORE` 调 `parse_index_load()` 解析元素类型（slice 目标拒绝）。
- `parse_assign()`（parser.c）：下标目标跳过绑定可变性检查——下标存储是 mutation 而非 rebinding，与简单下标存储一致（`let` 容器可改元素）。
- `emit_ir_index()`（irgen.c）：`LOAD_STORE` 发 `seq_get` 取元素值作操作数，并把 `KLR_SEQ_SET` 句柄（obj + index）存入 `exp->arg`。
- `emit_ir_inplace_assignment()`（irgen.c）：下标目标用句柄发 `seq_set`（parser 已拒绝 slice 目标，`slice_set` 分支不可达，已清理为 ASSERT）。用户类经 `SLOT_GET_ITEM` / `SLOT_SET_ITEM` 运行期分派到 `__getitem__` / `__setitem__`，与原生 seq/map 同路。

回归：`test/test-run/test_compound_assign_index.kl`（list / let-list / dict / 用户类）、`test_compound_assign_eval_once.kl`（下标副作用只求值一次）。

**求值顺序（2027-01-01）**：复合赋值统一为**目标先**——先求值目标（对象、下标、读旧值），再求值 RHS，最后运算 + 写回，与 Python / Go 的从左到右一致（`emit_ir_assignment()` 先 emit lhs LOAD_STORE 再 emit rhs）。旧值在 RHS 之前读取：`m[0] += bump()` 即使 `bump()` 改写 `m[0]`，加法仍用改写前的旧值。回归：`test/test-run/test_compound_assign_order.kl`（双侧副作用计数 + 旧值读取时机，JIT / 解释器双 RUN）。

</details>
