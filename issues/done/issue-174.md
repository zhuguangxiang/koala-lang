# 174. 字段赋值语句无行号信息：`__init__` 体内 `b <line>` 失败、`s` 步入显示调用方行号

← [返回问题索引](../issues.summary.md)

- [x] 字段赋值语句（如 `name = _name`）补行号信息（2026-12-20 完成，含 inplace / 元组 / 字段默认值同族路径）
- [x] `s` 步入无行号函数体时的停下点显示修正（不再借用调用方行号；断点登记显示同步修正）
- [x] 回归测试与三套验证（新增 2 个 lit；debug/release/asan 各 722/722 + C 全过）

### 详细描述

---

<details>
<summary>🔍 现象（issue-173 修复验证中发现）</summary>

`test/test_pkg/pkg_with/__pkg_with__.kl`（`--simple-ra` 编译）：

- `Res.__init__` 体 `name = _name`（第 8 行）：`b __pkg_with__.kl:8` →
  `no line 8`；第 9 行（`}`，隐式返回）同样 `no line 9`；
- `Counter.__init__` 体 `count = 0`（第 29 行）：`b __pkg_with__.kl:29` →
  `no line 29`；
- 从 `make:47`（`return Res(name)`）`s` 步入 `Res$__init__`，停下点显示
  `__pkg_with__.kl(47)Res$__init__()`——行号与源码行都是**调用方**的；
  `bt` 的 #0 帧同样显示 (47)。`p _name` 正常（名表完整）。

即整个 `__init__` 体没有任何 lineinfo 条目。

</details>

<details>
<summary>🧭 根因确诊（2026-12-20，单文件复现 + 代码走读）</summary>

**先排除 inline 嫌疑**：`koala --debug` 传 `-g` 且跳过 `--inline`
（`src/koala.c:109`）；`koalac -g` 不置 `enable_inline`，`kl_optimize`
管线也不含 inline pass。`--dump=code` 实证 `Point(1,2)` 生成
`new + move + call`，`__init__` 调用完整保留，**inline 确已关闭**。

真正根因：`emit_ir_simple_assignment`（`src/parser/irgen.c:4423`）
生成 `set_field` / `set_global` / `move` / `seq_set` / `slice_set`
存储指令后**从不调用 `SET_IR_LOC`**。行号目前只挂在 RHS 表达式生成的
指令上（字面量、二元运算、调用等）。`__init__` 体全是「字段 = 参数」
赋值：RHS 是参数（movable value，不生成指令），整条语句唯一生成的
`set_field` 无 loc → 整个函数体零 lineinfo。

后果链：

- `b <体内行>`：`dbg_find_line_pc` 找不到 → `no line N`；
- `b Point$__init__`：`dbg_first_stmt_pc`（`debug.c:108`）区间内无
  lineinfo，回退 `start_pc`；登记时模块级 `find_lineinfo(pc)` 借用
  **前一个函数**的行（复现中显示成 main 的 print 行 :12）；
- `s` 步入：停下点显示借用调用方行号（issue-173 验证中所见）。

同族缺 loc 路径（一并修复）：`emit_ir_inplace_assignment` 存储路径、
`build_tuple_target_store`、`emit_ir_fields`（字段默认值）。
波及面不止 `__init__`：任何 RHS 不产生新指令的赋值
（`b = a`、`g = local` 等）都缺行号。

</details>

<details>
<summary>🧪 最小复现（单文件，2026-12-20）</summary>

```kotlin
class Point {
    var x int
    var y int
    func __init__(_x int, _y int) {
        x = _x      // 第 5 行
        y = _y
    }
}

func main() {
    let p = Point(1, 2)
    print(p.x + p.y)
}
```

```sh
printf 'b 5\nc\nq\n' | koala --debug /tmp/ctor_bp.kl
# → (kldb) no line 5 in '/tmp/ctor_bp.kl'

printf 'b Point$__init__\nc\nbt\nq\n' | koala --debug /tmp/ctor_bp.kl
# → breakpoint 1 at /tmp/ctor_bp.kl:12 in Point$__init__()  ← 行号错（12 是 main 的 print 行）
```

`--dump=code`：`@Point::__init__` 三条指令（2×`set_field` + `ret_void`）
均无 lineinfo。

</details>

<details>
<summary>🧭 根因初步分析</summary>

字段赋值语句（OP_SET_FIELD 族）在 irgen/isel 路径丢失语句 loc，与
issue-172（`let x = <global>` 纯全局加载）同族但不同路径；issue-167 的
RET loc 修复在此无效，因为语句 loc 本身缺失。停下点显示借用调用方行号
是 `find_lineinfo` 未命中时的回退行为，待行号补齐后自然消失，但回退
语义本身也值得审视（显示 `?` 还是调用方行）。

</details>

<details>
<summary>📋 最小复现</summary>

```sh
mkdir -p /tmp/xdbg/test_pkg
koalac test/test_pkg/pkg_with/__pkg_with__.kl --cgen --write-klc --simple-ra \
    --package-name=test_pkg/pkg_with -o /tmp/xdbg/test_pkg/pkg_with.klc
printf 'pub class Res {\n    name str\n    pub __init__(_name str) {\n        name = _name\n    }\n}\nfunc main() {\n    let r = Res("x")\n    print(r.name)\n}\n' > /tmp/xdbg/field.kl
printf 'b field.kl:5\nc\n' | koala --debug /tmp/xdbg/field.kl
# no line 5 in 'field.kl'（字段赋值行断不上）
```

</details>

### 修复方案

---

<details>
<summary>🛠️ 建议修复策略（待讨论）</summary>

1. 排查 irgen/isel 字段赋值（set_field）路径的语句 loc 传递，参照
   issue-167 的 `emit_loc(insn, stmt->loc)` 做法；与 issue-172 一并排查
   「哪些语句类别整体缺 loc」；
2. 审视 `find_lineinfo` 未命中时的停下点显示回退语义；
3. 回归：`b <字段赋值行>` 可断、`s` 步入 `__init__` 显示自身行号；
   debug/release/asan 三套全量。

</details>

<details>
<summary>🛠️ 实施方案（2026-12-20，用户批准）</summary>

沿用 issue-167 先例（ret loc 仅 `-g` 下补，保持 release 行号密度）：

1. `ir.h` / `klr/insn.c`：`klr_build_move` / `klr_build_set_global` /
   `klr_build_seq_set` / `klr_build_slice_set` 改返回 `KlrValue *`
   （`klr_build_set_field` 已是），调用方得以 `klr_set_loc`；
2. `irgen.c` 四处存储路径在 `debug_info_enabled()` 下补语句 loc：
   `emit_ir_simple_assignment`（增 loc 参数）、
   `emit_ir_inplace_assignment`、`build_tuple_target_store`（增 loc
   参数）、`emit_ir_fields`（用字段声明 loc）；
3. `debug.c` 防御：`dbg_add_bp` 登记显示与停下点 / `bt` 显示
   （`dbg_print_location` / `dbg_backtrace`）校验 lineinfo 落在所属
   CodeObject 的 pc 区间内，无自身 lineinfo 的函数不再借用相邻函数行；
4. 新增 lit：`test_debug_break_init.kl`（`b <行>` / `b Point$__init__`
   命中、`bt` 行号正确、`s` 停下一赋值行）、`test_debug_break_move.kl`
   （普通函数 `b = a` 纯 move 赋值行可断）；
5. 回归：`./build-debug.sh` + `./test-debug.sh` 全量；受影响的既有
   debug 用例停点序列按新行为核对。

</details>

<details>
<summary>✅ 已实施（2026-12-20）</summary>

- `ir.h` / `klr/insn.c`：`klr_build_move` / `klr_build_set_global` /
  `klr_build_seq_set` / `klr_build_slice_set` 改返回 `KlrValue *`
  （同 issue-167 的 ret 改法），既有调用方忽略返回值不受影响。
- `irgen.c`：`emit_ir_simple_assignment`（增 `Loc` 参数，调用方传
  `stmt->loc`）、`emit_ir_inplace_assignment`、`build_tuple_target_store`
  （增 `Loc` 参数，两处调用方传语句 loc）、`emit_ir_fields`（字段声明
  loc）四处存储指令在 `debug_info_enabled()` 下 `klr_set_loc`。
- `debug.c`：`dbg_add_bp` 登记显示校验 lineinfo 的 pc ≥ 所属 CodeObject
  的 `start_pc`，越界置 `?`；新增 `dbg_frame_lineinfo` helper，
  `dbg_print_location` / `dbg_backtrace` 改用之，无自身 lineinfo 的
  帧不再借用相邻函数行。单步判定逻辑（`dbg_step_check`）未动。
- 新增 lit：`test_debug_break_init.kl`（`b 7` / `b Point.__init__`
  同 pc 去重、`bt` 行号正确、`s` 停下一赋值行）、
  `test_debug_break_move.kl`（分支保活的纯 move 赋值行可断）。
- 手动复现验证：`b 5` 命中 `Point$__init__():5`；`b Point$__init__`
  正确解析到 :5（原错显 :12）；`bt` / `s` 行号均正确。
- 回归：debug / release / asan 三套全量 lit 各 **722/722**，C 单测
  全过（16/16/15），无编译警告；既有 debug 用例停点序列无回归。

</details>

<details>
<summary>📌 已知限制（设计使然，非缺陷）</summary>

`-g` 是「**-O2 -g**」语义（`docs/koala_debug.md` §「opt 照开」）：
优化管线照常运行，被 DCE / 复制传播删除的源语句行**不可断点**。
首版 move 测试 `b = a; return b` 即被 DCE 整体删除（`--dump=ir`
实证 move 消失），属预期行为；测试改为分支二次赋值保活 move。
不为此另立缺陷 issue。

</details>
