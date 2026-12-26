# gh-163. -O2 de-ssa 重命名把 optional 使用点改写为非 optional local，判 nil 失效

← 返回 [问题列表](../issues.summary.md)

- [x] 修复：`phi_coalescing.c` PHASE B 跳过 `T?`/`T` 不匹配的使用点（合并照旧、不新增 move）
- [x] 回归：`test/test-run/test_ssa_optional_parity.kl`（-O1/-O2 × JIT/无 JIT 四 RUN 对拍）+ `test/test-ir/test_ssa_optional_coalesce.kl`（de-ssa 后 cmpne 操作数保持 `T?`、move 不增）
- [x] 验证：4 个最小复现 -O1/-O2 一致；全量 lit debug/asan（-O1 默认 756 过 / 1 败为存量 readline dist / 1 不支持）；-O2 库级 111/118（JIT 与无 JIT 一致），余 7 败为存量无关问题（见下）

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/163

---

### 详细描述

<details>
<summary><b>1️⃣ 现象：-O2 库级测试 46/118 失败，五类表现同一根因（2026-12-26 debug 实测）</b></summary>

临时把默认优化切到 `-O2`（驱动 `src/koala.c` + `libs/std/builtin/__pkg__.toml` 加 `--ssa`，验证后还原）编译全量库：30/30 包编译通过，118 个测试文件 72 过 46 败；`KOALA_JIT=0` 同样失败，排除 JIT。

| 类 | 受影响包（失败文件数） | 表现 | gdb 崩溃点 |
|---|---|---|---|
| ① to_obj 断言 | argparse(2)、shlex(3)、sse(1)、wombat 启动 | `object.h:316` tag ≤ 65 的值被当对象 | `shlex$__init__` → `str.len` |
| ② while-let 判 nil 失效 | itertools(9)、collections(2) | 循环多走一轮绑定 nil / 死循环 | `vm_ops.h:367`（无 JIT） |
| ③ 原生调用参数 tag 错 | socket(4)、tls(2)、http(6)、redis(5) | `_sys_socket` 第 3 参非 int | `_dial_one`（`if let p = spec.protocol()`） |
| ④ 段错误 | readline(6) | JIT 段错误 / 解释器 to_obj | `Editor$_edit` |
| ⑤ gc OOM | sqlite3(3) | `fetchall` 的 `while let row = fetchone()` 死循环 append | `Cursor$fetchall` |

wombat/test_nojit 失败为 ① 的下游。

</details>

<details>
<summary><b>2️⃣ 最小复现（三个独立 .kl，-O1 全对、-O2 全错）</b></summary>

② while-let（-O2 JIT 死循环打印 nil；无 JIT 在 `vm_ops.h:367` 断言）：

```kl
class Counter {
    var n = 0
    pub func next() int? {
        if self.n >= 3 { return nil }
        self.n = self.n + 1
        return self.n
    }
}
let c = Counter()
var n = 0
while let x = c.next() {
    print(x)
    n = n + 1
}
print(n)          // -O1: 1 2 3 3；-O2: 1 2 3 nil nil …
```

① if-let as（-O2 `to_obj` 断言；-O1 输出 0/2/7）：

```kl
func f(punctuation_chars bool | str = false) str {
    var punct = ""
    if let text = punctuation_chars as str {
        punct = text
    } else if let on = punctuation_chars as bool {
        if on { punct = "();<>|&" }
    }
    return punct
}
print(f().len())
print(f("xy").len())
print(f(true).len())
```

③ if-let method（-O2 无 JIT `OP_JMP_INT_NE_IMM` 断言；-O1 输出 100）：

```kl
class Spec {
    var p int? = nil
    var k = 1
    pub func protocol() int? { return self.p }
    pub func kind() int { return self.k }
}
func f(s Spec) int {
    var sock_type = 100
    if s.kind() == 2 { sock_type = 200 }
    var proto = 0
    if let p = s.protocol() { proto = p }
    return proto + sock_type
}
print(f(Spec()))
```

⑤ 与 ② 同构（`while let row = fetchone()`），④ 为编辑器内同类 optional 用法。

</details>

<details>
<summary><b>3️⃣ IR 证据（`koala -O2 --dump=ssa`，③ 复现的 @f）</b></summary>

`After ssa/sccp/gvn/licm` 各阶段均正确——判 nil 读 `T?` 原值：

```text
%2 = get_field %s repro-dial.Spec, p(index=0)
%3 = cmpne %2 int64?, nil
branch %3 bool, label %bb3, label %bb4
%bb4: %proto.phi.0 = phi %2 int64?, 0 int64
```

`After de-ssa` 出错——判 nil 被改写到解包后的 `int64` local：

```text
%lc.proto.phi.0 = local int64
%2 = get_field %s repro-dial.Spec, p(index=0)
move %lc.proto.phi.0 int64, %2 int64?      ; 解包 move（等价 -O1 的绑定 move，应保留）
%3 = cmpne %lc.proto.phi.0 int64, nil      ; ❌ isel 按非 optional 选指令，判 nil 失效
```

链条：irgen 对 while-let/if-let 生成 `move 绑定(T), 值(T?)` + `cmpne 值(T?), nil`（irgen.c:4906-4908）→ SSA 把解包 move 当透明 copy（ssa.c:298），phi 的 `ts` 取绑定 local 的 `T`（insn.c:503）而操作数为 `T?` → coalescing 按活跃性合并（无类型区分，本身可行：TValue 装得下 nil）→ **PHASE B（phi_coalescing.c:1127-1141）把成员的所有非 phi 使用点无差别重命名为类 local**，判 nil 的 `cmpne` 也读到 `T` 类型 local，isel 按声明类型选 `JMP_INT_NE_IMM`/非 optional 规则 → 判 nil 失效。

与 gh-160 一期（SSA 前补跑 const_copy_prop）无直接关系：出错发生在 de-ssa，SSA/SCCP/GVN/LICM 阶段 IR 均正确。

</details>

---

### 修复方案

<details>
<summary><b>🔧 PHASE B 跳过 optional 不匹配的使用点（不新增 move）</b></summary>

`src/parser/opt/phi_coalescing.c`：

- 新增 `_optional_mismatch(TypeSpec *a, TypeSpec *b)`：恰一方 `type_is_optional()` 时为真。
- PHASE B 的 `use_foreach_safe` 循环在 `set_operand` 前判断 `_optional_mismatch(val->ts, lc->ts)`，为真则 `continue`：该使用点保留读原 SSA 值（其寄存器本就存活到此处，无新指令、无新活跃区间）。
- 双向防护：`T?` 成员并入 `T` 类 → 判 nil 保持读 `T?`；`T` 成员并入 `T?` 类 → 算术不被改成 optional 规则。
- 合并判定、干涉分析、A1/A2 move 插入均不动；move 数量与修复前持平（解包 move 即 -O1 的绑定 move）。

不采用的替代：合并判定加类型守卫（会多出 move）；phi ts 取 `T?`（下游需补 cast，改动面大）；SSA 构建保留解包 move（影响 UNWRAPPED/传播形态，风险大）。

> 2026-12-27 补记（[gh-167](../issue-gh-167.md)）：本守卫只覆盖**非 PHI 成员**的使用点；PHI 成员在
> PHASE B 走 `replace_all_uses_with(lc, val)`，判 nil 的读点被整体改名、optional 丢掉 → isel 落到
> `OP_NUM_NE`、兜底 `__ne__` 把 `nil != nil` 判为真（readline `-O2` 崩溃根因）。PHI 没有自己的定义，
> 不能像非 PHI 那样只跳过单个使用点（跳过后那个使用点无值可读），所以那个 shape 只能在**合并阶段**
> 拒绝：gh-167 新增 `_phi_optional_clash`。即「不采用的替代：合并判定加类型守卫」对 PHI 成员是唯一选择。

</details>

<details>
<summary><b>🧪 回归与验证</b></summary>

- `test/test-run/test_ssa_optional_parity.kl`：-O1/-O2 × JIT/`KOALA_JIT=0` 四 RUN 输出对拍；覆盖 while-let（含循环 append）、if-let as 双分支、前置 phi + if-let method、`T?` phi 判 nil、`x!` 解包 nil 的 panic/警告一致性（若不一致停下另报，不顺手改 ssa.c）。
- `test/test-ir/test_ssa_optional_coalesce.kl`：FileCheck 检查 de-ssa 后 `cmpne … int64?, nil`、move 条数不增。
- 4 个最小复现 -O1/-O2 一致 → 全量 lit（debug/asan）→ 删 `.klc` 重跑 -O2 库级 118 测试；如仍有失败（如 readline 另有原因）停下另报。

</details>

<details>
<summary><b>✅ 验证结果（2026-12-26，修复后实测）</b></summary>

- 4 个最小复现 `-O1`/`-O2` × JIT/`KOALA_JIT=0` 输出完全一致；`After de-ssa @f` 恢复 `cmpne %2 int64?, nil`，move 数 4→4 不增。
- 全量 lit（**还原 -O1 默认后**）：debug 与 asan 均 **756 过 / 1 败 / 1 不支持**（758 项，含 2 个新增测试）。唯一失败 `test_readline_exit_seq` 为修复前 -O2 编译器所建 readline dist 的陈旧产物（`to_obj` 断言），重建 dist 后消除；其余在临时 -O2 默认下出现的 ~19 个失败均为 -O1 硬编码 IR CHECK 的伪报，非回归。
- -O2 库级（固定编译器重建 std+koala dist）：**111/118 过，JIT 与 `KOALA_JIT=0` 完全一致**（修复前 72/118）。五类 optional 现象全部消除：argparse、collections、http、itertools、socket、sqlite3、sse、tls、shlex(quote/split) 全过。
- 余 7 败为**存量、与优化级别无关**的独立问题（非本单）：readline 6 个（`-O1` 同样段错误，installed 0.545 旧 dist 却过，属当前树 readline/运行时存量缺陷）、shlex `test_lexer` 1 个（`-O1`/`-O2` 同样 `"" != "conf.txt"` 断言）。
- 对照实验：临时注释 `_optional_mismatch` 守卫重建后，`test_number_move_no_prop`/`test_number_narrow_values`/`test_class_to_trait` 在 -O2 下**仍同样断言**（isel.c:395 / isel.c:1181），恢复守卫后依旧——证明是 -O2 既有 isel 缺口，与本修复无关，已立 [gh-164](../issue-gh-164.md)。

</details>

<details>
<summary><b>🔗 关联与后续</b></summary>

- [gh-160](issue-gh-160.md)：SSA 常量折叠/诊断线，一期已完成；本单与其无关（de-ssa 阶段）。
- [gh-161](issue-gh-161.md)（已修复）：phi coalescing CFG 干涉，同文件不同缺陷。
- [gh-164](../issue-gh-164.md)：-O2 下 isel 断言（双常量二元未折叠 / trait 恒等 cast 未消除），对照实验证明为存量缺口，不在本单修复。
- 更正：`KLR_INSN_FLAGS_UNWRAPPED` **并非死标记**——`insn_oper_ts`（ir.h:1018-1026）读取它，isel.c:371/1697/1711 与 const_copy_prop.c 多处使用，lvn.c:57 显式将其排除出 key。修复后保留在 `T?` 值上的使用点正依赖此标记，使 isel 仍按解包后的 `T` 选指令。cgen.c / jit.c 均不直接读 SSA 值 `->ts`（类型 lowering 全在 isel 经 `insn_oper_ts`），故保留 `T?` 操作数无下游 lowering 风险。

</details>