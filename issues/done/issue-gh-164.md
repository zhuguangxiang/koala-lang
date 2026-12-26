# gh-164. -O2 下 isel 断言：双常量二元未折叠 / trait 恒等 cast 未消除

← 返回 [问题列表](../issues.summary.md)

> **本单已并入 [gh-166](../issue-gh-166.md)**（严格对齐 const_copy_prop 超集伞形单，2026-12-26）：
> 两项（内联后窄化双常量 isel.c:395、恒等 cast isel.c:1181）在 gh-166 项 4/5 逐项跟踪实现；
> math 触发源属 float 折叠缺口（gh-166 项 1）。本单关闭（superseded，非修复完成），本页保留历史记录。

- [ ] 修复：双常量二元式在 isel 前折叠（或放宽 isel.c:395 断言补折叠）
- [ ] 修复：消除 `cast T to T` 恒等 cast（isel.c:1181 分支不再误入）
- [ ] 回归：为 `test_number_move_no_prop` / `test_number_narrow_values` / `test_class_to_trait` 启用 -O2 RUN

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/164

---

### 详细描述

<details>
<summary><b>1️⃣ 现象：-O2 编译三个 lit 测试触发 isel 断言（-O1 正常）</b></summary>

| 测试 | 断言位置 | 断言条件 |
|---|---|---|
| `test/test-run/test_number_move_no_prop.kl` | `src/parser/backend/isel.c:395` `isel_lower_binary` | `insn->flags & KLR_INSN_FLAGS_INLINED` |
| `test/test-run/test_number_narrow_values.kl` | `src/parser/backend/isel.c:395` `isel_lower_binary` | 同上 |
| `test/test-run/test_class_to_trait.kl` | `src/parser/backend/isel.c:1181` `isel_lower_cast` | `ts_symbol_is_trait(src_ts) && ts_symbol_is_klass(dst_ts)` |

复现：`koala -O2 test/test-run/<file>.kl`，koalac 被 signal 6 中止。

</details>

<details>
<summary><b>2️⃣ 初步根因</b></summary>

- **isel.c:395**：`if (c1 && c2) ASSERT(INLINED)`——二元运算两侧均为常量却无 INLINED 标记。正常应由 SCCP/GVN 折叠或内联标记；-O2 下某些二元式（如窄化整型 `int8`/`uint8` 移入 `int64` local 后）既未折叠也未标 INLINED，落到 isel 触发断言。
- **isel.c:1181**：`cast %15 Animal to Animal` 恒等 cast（单例类 `Self2.me() Animal = self`）未被消除，进入 klass→klass 分支但 src/dst 同为 trait，断言失败。

</details>

<details>
<summary><b>3️⃣ 与 gh-163 无关（对照实验已证明）</b></summary>

临时注释 [gh-163](issue-gh-163.md) 的 `_optional_mismatch` 守卫后重建，这三个测试在 -O2 下**仍同样断言**；恢复守卫后依旧。说明是 -O2 管线既有的 isel lowering 缺口，与 gh-163 的 de-ssa optional 重命名修复无关。gh-163 修复后 -O2 库级测试已从 72/118 提升到 111/118。

</details>

---

### 修复方案

<details>
<summary><b>🔧 建议方向（待讨论）</b></summary>

- 双常量二元：在 isel 前确保折叠，或放宽断言为对非 INLINED 的双常量式补折叠。
- 恒等 cast：在 SSA/irgen 阶段消除 `cast T to T`。
- 修复后为上述三个测试启用 -O2 RUN（当前仅 -O1）。

</details>

<details>
<summary><b>📌 gh-160 二期后的进展（2026-12-26 实测）</b></summary>

- `koalac --ssa`（含 `--fusion --tail-call`，**不含 inline**）下三个测试均已通过
  （exit 0，无 isel 断言）：二期 SCCP 完整 cast 折叠（同类型解包）与类符号比较
  消除了触发断言的 IR 形态。
- 但 `koala -O2` 默认额外传 `--inline`（koalac 的 inline 默认关闭，koala 默认开启），
  内联后重新暴露双常量二元 / 恒等 cast，**仍触发 isel.c:395 / isel.c:1181 断言**。
- 故本单**未完全修复**：剩余缺口在 inline + SSA 交互（内联体常量未折叠 / 恒等 cast
  未消除），与 gh-160 二期的 INLINED 诊断豁免（只折叠不报错）相邻但独立。
- 三个测试当前 lit RUN 仍为默认 -O1，启用 -O2 RUN 需待 inline 缺口修复。
- 2026-12-26 补记：koala/math 的 `INF = 1.0/0.0` / `NAN = 0.0/0.0` 触发同一
  isel.c:395 断言，但 `--no-inline` 仍崩——inline 无关的浮点除零折叠缺口，
  归入重开的 [gh-160](issue-gh-160.md)（三期）；本单聚焦 inline 交互与恒等 cast。

</details>