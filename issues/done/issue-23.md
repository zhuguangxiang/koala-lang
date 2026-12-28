# 23. 全局可选变量判空收窄后使用，ir_cast panic（既有缺陷）

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复 —— shadow LOAD 对 `VAR_SCOPE_GLOBAL` 先 `klr_build_get_global` 再按需 cast，`44b1c754`（2026-11-22）落地
- [x] 回归测试已落地 —— `test/test-run/test_narrow_global.kl`（同提交新增，一并覆盖 [#25](issue-25.md)）
- [x] ⚠️ STORE / LOAD_STORE 路径已复核 —— 收窄域内回写不崩（见「验证」）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

```
var gs str? = nil
func main() { gs = "hi"; if gs != nil { print(gs.len()) } }
```

编译崩溃：`panic: 'ir_cast' op requires a reg value or const`，**plain 与 --ssa 均触发**；与函数值无关，`str?` 即复现。

> **2026-12-28 复核注**：原文的 `--ssa` 是当年直接给 `koalac` 的选项名。驱动侧现在用 **`koala -O`** 选择该流水线（[src/runtime/args.c:126](../../src/runtime/args.c#L126)）：带 `-O` = SSA + SCCP / GVN / LICM，不带 = traditional（const/copy prop、LVN、DCE、CFG cleanup）。故「plain 与 --ssa 均触发」对应今日的「`koala` 与 `koala -O` 均触发」，两条流水线均已复核通过（见「验证」）。

</details>

<details>
<summary><b>🧠 根因</b></summary>

`emit_ir_ident` 的 `SYM_SHADOW_VAR` LOAD 路径（`irgen.c` 约 580-588 行）对全局变量**直接取 `origin->ir_val`（`KLR_VALUE_GLOBAL`）送 `klr_build_cast`**，未先 `klr_build_get_global` 加载；cast 只接受 reg/const。

</details>

<details>
<summary><b>💥 影响</b></summary>

所有「**全局**可选变量判空后直接使用」的写法不可用（**局部变量正常**）。

与 #22 修复无关，修复前即存在。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法（原文）</b></summary>

shadow LOAD 对 `VAR_SCOPE_GLOBAL` **先 `klr_build_get_global` 再按需 cast**（与 `SYM_VAR` LOAD 的全局路径一致）。

⚠️ STORE / LOAD_STORE 路径同理需检查。

</details>

<details>
<summary><b>🛠 已实施（2026-11-22，`44b1c754`）</b></summary>

按建议修法落地，且**顺带修了字段（`VAR_SCOPE_FIELD`）路径**。当前 `src/parser/irgen.c:580` 起的 `SYM_SHADOW_VAR` LOAD 分支（[irgen.c:589](../../src/parser/irgen.c#L589)）：

```c
if (exp->ctx == EXPR_CTX_LOAD) {
    if (!type_is_optional(ts)) {
        KlrValue *val;
        if (var_sym->scope == VAR_SCOPE_GLOBAL)      val = klr_build_get_global(&bldr, origin->ir_val);
        else if (var_sym->scope == VAR_SCOPE_FIELD)  val = klr_build_get_field(&bldr, METHOD_SELF, origin->ir_val, origin->ts, "");
        else                                         val = origin->ir_val;

        if (val->ts != ts) { ... klr_build_cast(&bldr, val, ts, "") ... }
```

即「先加载成 reg，再按需 cast 解箱」，局部变量/参数保持原直取路径作对照组。同提交另含 `klr_build_get_global` 的第二处调用（`exp->ir_val` 赋值路径）。

</details>

<details>
<summary><b>🧪 测试（实际落地）</b></summary>

原文建议的 `test/test-run/test_global_optional_narrow.kl` 未使用该名称，实际由同提交新增的 **`test/test-run/test_narrow_global.kl`**（77 行，`// RUN: koala %s | filecheck %s`）承担，覆盖面超出原建议：

- 全局 `str?` / `int?` / trait 类型变量，`is` / `!= nil` / `== nil` 三种收窄；
- 类字段（`B.x/y/z/s`）同样四种；
- 局部变量与参数作对照组（`local` / `local_nil`）；
- `== nil` 的 **else 分支**收窄、`!(gs is A)` 的否定 `is` 在 else 收窄；
- **while 条件内收窄 + 循环体内对 origin 回写**（`gw = nil`），即原 ⚠️ 关注的写路径；
- 收窄不外泄（块结束后 `print(gi)` 仍为可选值）。

</details>

<details>
<summary><b>🧪 验证（2026-12-28 复核）</b></summary>

koala 0.579.0（build 606）与 HEAD（`52235ec9`）debug 构建，**两条 IR 流水线**（traditional `koala` / SSA `koala -O`）结果一致：

| 用例 | `koala` | `koala -O` |
|---|---|---|
| 本单原复现（全局 `str?` 判空取 `.len()`） | `2` | `2` |
| 全局 `int?` 判空后算术 | `8` | `8` |
| `== nil` + else 分支收窄 | `2` | `2` |
| `while gs != nil` 循环内收窄 | `2` | `2` |
| **收窄域内回写** `gs = "yo"; print(gs.len())`（⚠️ STORE 关注项） | `2`，不崩 | `2`，不崩 |
| 收窄后调方法 `gf.upper()` | `ABC` | `ABC` |
| `test_narrow_global.kl` 整跑 | 14 行输出与 14 条 `CHECK` 逐行相符 | 同左，逐行相符 |

解释器路径另以 `koala --no-jit`（等价 `KOALA_JIT=0`）复跑原复现 → `2`。

绕过驱动直接按原报告用词跑 `koalac`（映射见 [src/koala.c:92](../../src/koala.c#L92)：`-O` → `--ssa`，无 `-O` → `--opt`）：`--opt` 与 `--ssa` 下，本单复现、[#25](issue-25.md) 复现、`test_narrow_global.kl` 三个输入均干净产出 `.klc`，无 `ir_cast` panic。根因在 irgen 的 shadow LOAD 造图阶段，早于流水线选择，故两条必然同崩同修 —— 原记录「plain 与 --ssa 均触发」与此吻合。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#25](issue-25.md)：同一根因、同一条 cast 路径的 trait `is` 收窄形态，随本单一次修掉，两份记录同期结案。
- 记录于 2026-11-21（修复 #22 期间探测发现）；修复落在 `44b1c754 "feat:koala/plot & fix bugs"`（2026-11-22 09:12），但状态未回写，故本页长期挂在未修复列表。

</details>
