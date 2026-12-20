# 66. 无法创建空的元组列表 `list[(int, int)]`

→ [返回索引](../issues.summary.md)

- [x] 已修复并关闭（2026-12-20）：两条空元组列表路径均可用（构造器 + 声明类型空字面量），诊断带 file:line；新增回归 test_empty_tuple_list.kl，koala/re 绕过已清理

> 来源：`docs/Koala_TODO.md` §44（2026-11-01，to fix）

---

### 详细描述

<details>
<summary><b>📌 起因</b></summary>

给 `re.Match` 加 `regs` 字段（`list[(int, int)]`）时发现：两条「起一个空元组列表」的路径都失败；**非空字面量可用**，所以 `koala/re` 从 `[(a, b)]` 开始再 append。

</details>

<details>
<summary><b>1️⃣ `list[(int, int)]()` 让编译器 abort（期望 1）</b></summary>

```kl
func main() {
    let xs = list[(int, int)]()
    xs.append((1, 2))
    print(xs.len())
}
```

报 `koalac: parser_expr.c:2622: parse_index_new_type: Assertion 'arg->ts->kind == TYPE_TYPE || arg->ts->kind == TYPE_GENERIC_VAR' failed.`

元组类型两者都不是；而 `list[str]()` 正常。

</details>

<details>
<summary><b>2️⃣ `[]` 不从声明类型取元素类型，且报错是裸露的内部信息（期望 1）</b></summary>

```kl
func main() {
    var xs list[(int, int)] = []
    xs.append((1, 2))
    print(xs.len())
}
```

编译器打印 `lhs: std/builtin.list<Lstd/builtin.tuple<jj>;> =/= rhs: std/builtin.list<o>` 后失败，**没有文件名与行号**：空字面量保持 `list[any]`，没有取声明的元素类型。

</details>

<details>
<summary><b>✅ 可用的变通</b></summary>

`let xs = [(1, 2)]` 后接 `xs.append((3, 4))` 可编译，打印 `2`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施（随编译器演进修复，2026-12-20 核实）</b></summary>

- `parse_index_new_type` 已重写（现 `src/parser/parser_expr.c`）：旧断言改为带位置的 `kl_error`，元组类型显式放行，`list[(int, int)]()` 正常编译运行。
- 空字面量从声明类型取元素类型：`var xs list[(int, int)] = []` 正常，append / 解构 / 迭代均通过。
- 诊断带 file:line：错误类型 append 报 `expected 'tuple[int64, int64]', but got 'int64'`；真不匹配报 file:line + lhs/rhs 明细。

</details>

<details>
<summary><b>✅ 验证与清理（2026-12-20）</b></summary>

- 新增回归 `test/test-run/test_empty_tuple_list.kl`：构造器路径、声明类型空字面量（var/let）、三元组、嵌套元组元素类型（`list[(list[str], int)]`）。
- `libs/koala/re/match.kl` 绕过清理：`regs` 改为 `list[(int, int)]()` 空起步 + 统一循环（i 从 0 到 groups），删除过时 Koala_TODO §44 注释；re 包 5/5 通过（test_find 45/45 断言 regs 偏移不变）。
- 全量回归：build-std-koala-examples（std/koala 全库构建 + 测试，JIT 开/关）+ test-debug 全绿（lit 720/720、C 16/16）。

</details>