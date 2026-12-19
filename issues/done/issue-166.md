# 166. `typeof(expr) == <type>` 编译 panic：类字面量 KLASS 操作数未物化

→ [返回索引](../issues.summary.md)

- [x] 已定位 lowering 路径：`emit_ir_binary` → `klr_build_cmp`，类字面量是 `KLR_VALUE_KLASS`，被 kind 检查拒绝（根因已确认）
- [x] 修复并新增回归用例：EQ/NE 放宽 + 元类型物化 + 常量折叠 + DCE 纯度 + printer，3 个回归测试全剖面 PASS

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`typeof(调用结果) == 类型` 使 koalac 编译期 panic（signal 6），
inline / no-inline 两剖面均崩溃；**542 安装版同样复现**（存量问题，
与 --debug / simple RA 改动无关）。单独 `print(typeof(f(3.14)))` 正常
（输出 `<class 'float64'>`），崩溃只出现在与类型做 `==` 比较时。

实际 panic 点（gdb 确认）：`src/parser/klr/insn.c:351 klr_build_cmp` 的
RHS kind 检查，`code=OP_BINARY_EQ`。安装版 0.529 报错文案里的 'add' 是旧版
`klr_build_cmp` 从 binary 复制粘贴的措辞（git 历史可证），当前源码已改为
'cmp'；**lowering 路径一直是 cmp，与 add 无关**。

</details>

<details>
<summary>🧪 最小复现</summary>

```
func f(n float32) float64 { return float64(n) }
func main() { print(typeof(f(3.14)) == float64) }
```

```
$ koala tpb.kl
panic: 'add %x, %y' requires both reg vars/consts   ← 旧安装版文案，当前源码为 'cmp'
koala: 'koalac' killed by signal 6
```

与调用结果无关：`print(typeof(10) == int)` 同样崩溃。
任何类字面量直接参与 `==` 都会崩。

</details>

<details>
<summary>🧭 根因分析（已确认）</summary>

**语义检查正确且通过**（`parse_binary`，parser_expr.c:4665）：

1. `typeof` 声明为 `pub func typeof(obj any) type`，LHS 的 ts 是 `type` 类；
   类字面量 `float64` 的 ts 是 TYPE_TYPE 元类型（typespec.c:172），也是 `type` 类。
2. `==` 按 LHS 类型解析 `__eq__`：`type` 类虽未显式声明 `__eq__`，但
   `add_root_equatable`（parser.c:3964）给每个类自动补 `Equatable[type]`，
   `inherit_trait_methods`（parser.c:4663）把 trait 的 `__eq__(other type) bool`
   注入类 stbl。**每个类都有默认 `__eq__`，所以语义检查必然通过**。
3. 元数（1 参）与 RHS 兼容性（`type` vs `type`）检查均通过，结果 bool。

对照实验（安装版运行）：

- `typeof(x) > float64` → 干净报错 "operator '>' is not defined in type 'type'"
  （`type` 无 Comparable，stbl 无 `__gt__`，parser_expr.c:4841），拒绝路径正常。
- `let t = typeof(10); let u type = int; print(t == u)` → `true`；
  `print(t == typeof("x"))` → `false`。两个寄存器型 `type` 值比较编译运行都正常。

**缺陷在 irgen**：`emit_ir_binary`（irgen.c:2238）把 RHS 的类字面量以
`KLR_VALUE_KLASS`（`klr_add_klass` 产生的类常量）直接传给 `klr_build_cmp`，
后者只接受 CONST/INSN/PARAM（insn.c:344-352）→ panic。

gdb backtrace（follow-fork 到 koalac 子进程）：

```
#5 klr_build_cmp (code=OP_BINARY_EQ) at insn.c:351
#6 emit_ir_binary at irgen.c:2238
```

</details>

---

### 修复方案

<details>
<summary>🛠️ 已实施</summary>

最终修法比原提案更彻底：不在 irgen 物化绕过，而是「比较合法化 + 编译期折叠 + DCE 收尾」，五处改动：

1. **`klr/insn.c` `klr_build_cmp`**：EQ/NE 放宽操作数 kind 约束，额外接受符号常量
   （`allow_sym = (code==EQ || code==NE)` + `klr_is_sym_const`），类字面量
   `KLR_VALUE_KLASS` / `EXT_KLASS` 不再 panic；序比较（`<` / `>` 等）保持严格 reg/const 要求。
2. **`backend/isel.c` `lower_type_value`**：类符号物化进 `type` 局部时改用
   `type_type_spec()`（元类型），而非类自身的实例 ts。否则作为比较操作数会按类的实例
   类型（如 int）选规则，对 TypeObject 误发 `OP_INT_EQ`。
3. **`opt/const_copy_prop.c` `do_fold`**：新增 `is_class_symbol`，EQ/NE 分支当两操作数
   都是类符号时按指针相等折叠为 bool 常量（`T==T`→true、`T1==T2`→false，`!=` 相反），
   `klr_const_bool` + RAUW。irgen 把每个类引用解析到同一符号指针，指针相等即同类。
4. **`opt/dce.c` `has_side_effect`**：EQ/NE 独立 case——两操作数都是类符号时返 0（纯，
   类型对象身份比较，不会调用用户运算符），否则 `!is_value_insn`。折叠后的死比较被
   DCE 删除，isel 不再物化 `load_type`。按操作数「是否类符号」精确区分：用户类**实例**
   比较（操作数是 local）仍保守保留，不误删带副作用的 `__eq__`。
5. **`klr/printer.c`**：补 `print_load_type_insn` + `case OP_LOAD_TYPE`，`--dump=lir`
   能打印 `load_type`（此前缺该 case）。

新增回归用例：

- `test/test-run/test_type_eq.kl`：23 断言、4 剖面（JIT / JIT=0 × inline / no-inline），
  覆盖 `typeof(x)==T`、`T==typeof(x)`、字面量 `T1==T2` 与 `==` / `!=`。
- `test/test-run/test_type_eq_fold.kl`：IR 级、2 剖面（`--dump=lir` ± `--no-inline`），
  `CHECK-NOT: load_type / num.eq / num.ne` 限定 `@main`，守护折叠 + DCE 消除死比较。
- `test/test-kl/test_type_eq_errors.kl`：`type` 仅继承 Equatable，序比较仍在语义层拒绝
  （irgen 之前 abort），不触及 `klr_build_cmp`。

</details>

<details>
<summary>✅ 验证</summary>

build/debug 二进制 + `source env.sh`，lit 跑三个用例全剖面 PASS：`test_type_eq.kl`（4）、
`test_type_eq_fold.kl`（2 IR）、`test_type_eq_errors.kl`（1）。副作用探针（带 `print` 的
`__eq__` 死实例比较）正确保留输出，证明 DCE 未误删。全量回归未引入新失败（59 个既有失败
源自并行调试器 / RA 重构 `koalac.c:683 UNREACHABLE`，与本 issue 无关，带修复 / 注释两态数量一致）。

</details>

<details>
<summary>📌 已知限制</summary>

`typeof(b)==Box`（LHS 是运行期 INSN，非类符号）不折叠，保留运行期 `load_type + num.eq`，
属正确行为（运行期类型未知）。仅当两操作数都是编译期类符号时才折叠。

</details>