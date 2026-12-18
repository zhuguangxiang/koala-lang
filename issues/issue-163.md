# 163. 构造路径 `new` + `call __init__` 的合并分析与分级优化方案

← 返回 [问题列表](issues.summary.md)

- [ ] 分析已完成：默认内联下空 `__init__` 与 ≤8 指令单块 `__init__` 已被内联消除（`--dump=code` 实证）
- [ ] 未实施（用户决定暂缓）：第 1 步——`inline.c` 给 `__init__` 单独放宽指令数上限
- [ ] 未实施（可选）：第 2 步——多基本块 `__init__` 内联（复用递归自内联的拼接逻辑）
- [ ] 不做：跨模块类构造内联（需跨模块 IR / `.klc` 带函数体，独立大特性）
- [ ] 最后手段：后端末尾 `OP_NEW_INIT` 超级指令窥孔合并，仅当第 1/2 步后 bench 仍显示构造开销显著

> 来源：OSR 收尾后讨论「`call __init__` 能否折叠进 `OP_NEW`」。本条为**完整讨论记录 + 待实施方案**，用户明确「先不做」，留档待后续按数据决定。
>
> **总结论**：技术上可以合并，但**不建议直接在 IR 层合并**。收益主要在解释器且不大（省 1–2 次分派 + self 搬移）；JIT 侧几乎无收益。更好的路径是：先确认空/小 `__init__` 已被内联消除（实证：**已做到**），再放宽 `__init__` 的内联门槛覆盖剩余场景；`OP_NEW_INIT` 超级指令只作最后手段，且只在后端末尾做。

---

### 详细描述

<details>
<summary><b>🔍 现状</b></summary>

`Foo(a, b)` 由 `emit_type_call`（`src/parser/irgen.c:1146`，TYPE_KLASS 分支）生成两条指令：

```text
new   rX, type_idx                      ; OP_NEW: R[rX] = kl_new_instance(tp)
call  @Foo:__init__(rX, a, b) -> void   ; 普通 OP_CALL flag=0，返回值丢弃
```

- 解释器 `vm_ops.h:653`：`OP_NEW` 只调 `kl_new_instance`（`typeobj.c:113`，按 `tp->objsize` 或字段数 `gc_alloc`）写 `rd`；JIT `jit.c:2720` 的 `emit_new`（`jit.c:1432`）走 helper `kl_jit_new`（`eval.c:773`），`__init__` 走现有直接调用路径。
- 没写 `__init__` 的类由 parser 自动补空函数（`parser.c:3432–3473`：遍历类成员找 `__init__` 声明，没有则 `stmt_from_func_decl` 合成一个空体的）。
- 字段默认值由 `emit_ir_fields`（`irgen.c:2937`，在 `irgen.c:3084` 只对 `__init__` 调用）写进 `__init__` 函数体开头，**不是分配时填**。所以「省掉空 `__init__` 调用」只对没有任何字段初始化的类成立。
- 不可变字段规则（`parser.c:4160`）：`__init__` 允许给自建对象的不可变字段赋值（`x = v` / `self.x = v`）。内联只是把 `set_field` 展开到调用方 IR，不经过 parser 的赋值检查，语义不受影响。
- 后端 `lsra.c:487`：`_do_lsra` 对 `__init__` 末尾统一补 return（irgen 阶段函数体可能没有显式 ret）。
- **默认开启内联时，空 `__init__`（体内仅 `ret_void`）与小的 `__init__` 已被 `inline.c` 内联消除**，构造处只剩 `new`（或 `new` + 若干 `set_field`）。所以「省掉空调用 + 内联小构造」这两步现状已覆盖大部分场景。

内联器现状（`inline.c`，766 行）：

- 管线位置 `koalac.c:613`：`kl_inline` 在 irgen 之后（泛型已全部特化）、`kl_optimize` 之前；被调先于调用方处理（bottom-up）。
- `direct_callee`（`inline.c:390`）：只认 `OP_IR_CALL`、无 `tp_args`、callee 是本模块 `KlrFunc`（`fn->module == m`）、实参个数匹配且都是 movable value。
- `can_inline`（`inline.c:219`）：非 `no_inline`、**单基本块**、≤ `INLINE_MAX_INSNS = 8` 条指令、以 `ret`/`ret_void` 结尾、无 phi/unreachable/中途 terminator、参数不被写（`def_count == 0`）、无 va_list；泛型替换（`TypeSubst`）时只允许 `GET_FIELD`/`SET_FIELD`/`LOCAL`/`MOVE`/`RET` 等 safe op——泛型类的读写型 `__init__` 恰好命中。

</details>

<details>
<summary><b>🧪 最小复现（--dump=code 实证）</b></summary>

| 源码 | 生成指令 | 是否内联 | 原因 |
|---|---|---|---|
| `P()`，无 `__init__`、字段无默认值 | `new r2, #0` | 是（调用消除） | 自动补的 `__init__` 仅 `ret_void` |
| `Q(i)`，`__init__` 只有 `a = _a` | `new` + `set_field` | 是 | ≤8 指令、单块 |
| `Box[int](3)`，泛型类 | `new` + `set_field` | 是 | 泛型读写字段方法有专门支持 |
| `Big()`，9 个带默认值的字段 | `new` + `move` + `call` | 否 | 字段默认值展开后 >8 指令（`INLINE_MAX_INSNS=8`） |
| `Two(2)`，`__init__` 含 if/else | `new` + `move` + `call` | 否 | 多基本块，内联器只处理单块 |

测试源码（`/tmp/ctor.kl`、`/tmp/ctor2.kl`，`koala --dump=code` 运行）：

```kotlin
class P { var x int; var y int }
class Q { var a int; func __init__(_a int) { a = _a } }
/* 循环里 let p = P(); let q = Q(i) */

class Big {
    var a int = 1
    /* ... b..h 共 9 个带默认值的字段 ... */
    var k int = 9
}
class Box[T] { var v T; func __init__(_v T) { v = _v } }
class Two {
    var a int
    func __init__(_a int) {
        if _a > 0 { a = _a } else { a = 0 }
    }
}
```

关键 dump 摘录：

```text
/* P() 与 Q(i)：调用已消除 */
0002:  new r2, #0
0003:  new r3, #1
0004:  set_field r3, r1, #0

/* Big()：9 个默认值超 8 指令上限，保留 move + call */
0000:  new r0, #0
0001:  move r3, r0
0002:  call flg=0, #1        ; Big.__init__

/* Box[int](3)：泛型类被内联 */
0004:  new r1, #1
0005:  load_int_imm r2, ti=0xb, #3
0006:  set_field r1, r2, #0

/* Two(2)：多块，保留 move + call */
0007:  new r2, #2
0008:  move r3, r2
0010:  call flg=0, #2        ; Two.__init__
```

</details>

<details>
<summary><b>📉 仍保留调用的场景</b></summary>

1. `__init__` 超过 8 条指令（字段多 / 默认值多，如 9 字段的 `Big`）。
2. `__init__` 含分支或循环（多基本块，`can_inline` 的 `func_num_blocks(callee) != 1` 直接拒绝）。
3. 跨模块类：`direct_callee` 要求 `fn->module == m`（`inline.c:397`），外部模块无函数体；且 `OP_NEW` 本身只支持本模块类型（`FORMAT_RIdx2` 的 16 位 local type_index），跨模块类的构造路径需另行核实。
4. 原生 `__init__` / `@noline`：`no_inline` 有意排除（`irgen.c:3112` / `irgen.c:3123`），不处理。
5. `--no-inline`：调试开关，全部保留调用，不处理。

</details>

<details>
<summary><b>⚖️ 直接合并 OP_NEW 的评估（曾讨论）</b></summary>

**设想的语义**：新增 `OP_NEW_INIT`，追加在 opcode 表末尾保持已有编号不变（`OP_LOAD_TYPE` 就是这样加的）：

```text
obj = kl_new_instance(tp)
args[0] = obj                        ; 直接写进调用区，作为 self
r = call tp.__init__(args, nargs+1)
if r 是 error → error
R[dst] = obj
```

**编码问题**：现有 `FORMAT_CALL` 是两个字（`flag:4 | ret:12 | nargs:8` + 32 位 payload），放不下 16 位 type_idx。两个办法：

- 改成三个字；
- 加载模块时把 `__init__` 缓存到 `TypeObject` 上，指令只带 `dst + type_idx + nargs`。

**收益估计**：

| 层 | 能省掉什么 | 估计效果 |
|---|---|---|
| 解释器 | self 搬进调用区的 move + 1–2 次指令分派 | 构造密集循环可能有几个百分点 |
| JIT | 一次 mov | 可忽略：`kl_jit_new` 本来就是 helper 调用，`__init__` 本来就是直接调用 |

**代价与风险**：

1. **挡住内联（最大问题）**：`__init__` 藏进单条指令后，内联器无法把小 `__init__`（几条字段赋值）展开进调用方；而「分配 + 若干 set_field」正是构造路径最大的潜在收益。所以合并只能放在优化之后、后端最后一步做。
2. **已有优化要跟着改**：`is_new_range`（`irgen.c:3788`，把 `range(...)` 的 new+call 整体折叠掉，依赖 `use_count == 1` 且唯一 use 是 5 操作数的 `__init__` 调用）、`dce`、`lvn` 都依赖 new/call 分离形态，需同时认识新指令或保证合并发生在它们之后。
3. **JIT 必须同步支持**：否则带这条指令的函数整体放弃编译，性能反而倒退。
4. **调用变体要处理**：跨模块类（`OP_NEW` 只支持本模块类型，跨模块构造路径需核实）；原生（C 实现）`__init__`；泛型类的参数转换在调用前完成（`emit_type_call` 里 `try_to_build_tp_args_cast` / `try_to_build_type_arg_cast`，`irgen.c:1183`），不受影响。
5. **GC 与错误报告**：对象直接写进调用区，仍在 GC 扫描范围内（`stack_top + max_call_args`），本身没问题；但 traceback 的 pc 语义和 issue-158 的过期槽清理需逐一核对。
6. **字节码格式变了**：需考虑 `.klc` 版本兼容。

</details>

---

### 修复方案

<details>
<summary><b>⏸️ 未实施（分级方案，按性价比排序）</b></summary>

**第 1 步：`__init__` 专用指令数上限**（改动小，收益直接，覆盖最常见的「字段多」场景）

`inline.c` 的 `can_inline` 中按被调函数名放宽上限，例如：

```c
#define INLINE_MAX_INSNS      8
#define INLINE_MAX_INIT_INSNS 24  /* constructors are mostly field stores */

int limit = INLINE_MAX_INSNS;
if (str_equal(callee->name, "__init__")) {
    limit = INLINE_MAX_INIT_INSNS;
}
if (bb->num_insns > limit) return 0;
```

- 理由：`__init__` 基本是「加载常量 + set_field」，指令便宜，展开后还能被 sccp / lvn 进一步优化。
- 代价：每个构造点复制一份初始化代码，需关注字节码体积和 JIT 代码体积（issue-160 已发现 I-cache 压力是瓶颈）；上限具体值用基准测试定。
- 只涉及 `inline.c`，十几行改动。

**第 2 步：多基本块内联**（改动大，可选，等第 1 步的 bench 数据再决定）

现内联器只处理单块函数。多块需要把被调函数的 CFG 拆开拼进调用方：切分调用所在的块、复制被调函数各个块、把返回改成跳到 continuation 块。

`inline.c` 里递归自内联用的 `self_inline_prepare`（`inline.c:563`）/ `self_inline_finish`（`inline.c:651`）已实现这种拼接（含 continuation、多块复制，上限 `SELF_INLINE_MAX_BLOCKS=16` / `SELF_INLINE_MAX_INSNS=32`），可抽成通用函数复用。建议先仅对 `__init__` 开放，并设更小的块数上限（如 ≤4）。

**第 3 步：`OP_NEW_INIT` 超级指令**（最后手段）

仅当第 1/2 步完成后 bench 仍显示构造密集循环被「move + call」拖慢：

- 在 cgen 阶段做窥孔合并：紧邻的 `new` + `call __init__` 才合并（优化全部跑完之后，不影响 `is_new_range` / `dce` / `lvn` / 内联）。
- opcode 追加表尾保持编号稳定；编码方案见「直接合并 OP_NEW 的评估」块。
- 解释器与 JIT 同步实现（否则函数 bail 倒退）；traceback pc、issue-158 过期槽、`.klc` 版本兼容逐一核对。
- 补 lit 测试。

**推进顺序建议**：先做第 1 步 + 构造密集 bench（`KOALA_JIT=0` 与 JIT 双跑，`--dump=code` 确认序列），用数据决定第 2/3 步是否值得。

</details>

<details>
<summary><b>✅ 验证计划（实施时执行）</b></summary>

- **新增 lit 测试**（`--dump=code` CHECK 生成指令）：
  - `P()` 只有 `new`，没有 `call`；
  - 9 字段的 `Big()` 在第 1 步之后 `CHECK-NOT: call`；
  - `--no-inline` 运行时调用保留；
  - 同时检查运行输出，默认 JIT 和 `KOALA_JIT=0` 两种情况都跑。
- **基准测试**：构造密集循环，对比改动前后的耗时和字节码 / JIT 代码体积，用来确定 `INLINE_MAX_INIT_INSNS` 的取值。
- **全量回归**：`./build-debug.sh` + `./test-debug.sh`。

</details>

<details>
<summary><b>🚫 不做</b></summary>

跨模块类构造内联：需要跨模块 IR 或 `.klc` 携带函数体，属独立大特性，不在本条范围内。

</details>
