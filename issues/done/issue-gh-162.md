# gh-162. irgen: range(10).end 直接字段访问在 get_field 处 panic（常量 range 未折叠）

← 返回 [问题列表](../issues.summary.md)

- [x] irgen dot-LOAD 常量对象物化为只读临时 local（折叠留给 opt）
- [x] 回归测试 `test/test-run/test_range_direct_field.kl`（默认 / `-O2` 双 RUN）
- [x] 全量回归双绿（`./test-debug.sh` + `./test-asan.sh`）

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/162

---

### 详细描述

<details>
<summary><b>1️⃣ 症状与最小复现（2026-12-26 debug 构建实测）</b></summary>

```kl
func f() int {
    return range(10).end
}
```

```text
$ koalac f.kl --opt   → panic: 'get_field' op requires a reg/param value（abort，exit 134）
$ koalac f.kl --ssa   → 同上
$ koalac f.kl --isel  → 同上（无优化也崩，与优化管线无关）
$ koalac f.kl         → 静默通过（enable_genir 未开启，不跑 irgen，掩盖缺陷）
```

绑定变量写法 `let r = range(10); r.end` 各管线均正常（`let` 物化为 local）；`for i in range(10)` 正常（for 下降已有 `klr_is_const` 分支，irgen.c:4249）。

</details>

<details>
<summary><b>2️⃣ 根因（gdb 栈坐实）</b></summary>

- `irgen.c` `emit_range_call`：常量参数的 `range(...)` 直接折叠为 `KlrConst`（`klr_const_range`），不产生指令；
- `emit_ir_dot` LOAD 分支无条件调 `build_get_field` → `klr_build_get_field`（`insn.c:821`）要求 obj 为 INSN/PARAM，遇 CONST 直接 panic。

调用栈：`kl_gen_ir → emit_ir_func_decl → emit_ir_return → emit_ir_visit_expr → emit_ir_dot:1799 → build_get_field:1560 → klr_build_get_field:821`。

存量缺陷：`irgen.c`/`insn.c` 无任何未提交改动，崩溃发生在 irgen（早于 `kl_optimize`/`kl_ssa_opt`），gh-160 一期折叠对照测试时暴露。

</details>

<details>
<summary><b>3️⃣ 影响范围</b></summary>

- 一切「常量 range 直接 `.start/.end/.step`」写法在任何开启代码生成的编译（`--opt/--ssa/--isel`，驱动 `-O1/-O2`）下崩溃。
- `get_range_info`（irgen.c:3802-3804）审计无虞：仅 param/local/insn 分支调用，const  iterable 走独立分支。
- tuple 下标走 `seq_get` 另一路径，不受本单影响。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修复（irgen 只发射 IR：常量物化为只读 local，折叠留给 opt）</b></summary>

`emit_ir_dot` LOAD 分支在 `build_get_field` 前判断 `klr_is_const(lhs_val)`：建一个匿名只读临时 local（`klr_build_local`）+ `klr_build_move` 常量进去，再对 local 取字段。与 `let r = range(10); r.end` 生成的 IR 完全同形，irgen 不做任何优化。

- 折叠仍由 opt 负责：`-O1` 与 `-O2`（一期 SSA 前补跑）都由 `const_copy_prop` 传播常量 + `do_const_range_fold` 折叠；不优化时运行时对 local 取字段，与 `let` 写法一致。
- 条件用 `klr_is_const` 而非仅限 range：panic 成因对所有常量对象通用。
- 匿名临时 local 写法沿用 irgen 既有先例（irgen.c:4619 多赋值求值暂存）。

**已否决方案**：irgen 直接调 `opt/fold.c` 的 `klr_fold_range_field` 在发射期折叠——irgen 只发射 IR 不做优化，前端 include `fold.h` 越层（`src/parser/` 下此前无任何文件引用 opt 头文件），已撤回。

</details>

<details>
<summary><b>✅ 验收清单</b></summary>

- [x] `range(10).end/start/step`、`range(1,10,2).end/start/step` 直接访问编译运行正确
- [x] 回归测试 `test_range_direct_field.kl` 双 RUN（默认 / `-O2`）通过
- [x] `./test-debug.sh`、`./test-asan.sh` 全量回归双绿

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [gh-160](../issue-gh-160.md)：一期折叠对照测试（`range(10).end` 一项）暴露本缺陷；本单修复后该对照测试方可落地。

</details>