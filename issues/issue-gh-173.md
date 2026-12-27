# gh-173. -O2 uint/int 混种窄化双常量未折叠致 isel.c:395 ASSERT(INLINED) 崩溃（原 gh-166 项 4）

← 返回 [问题列表](issues.summary.md)

- [ ] 1. **定修复方案**：非 optional 目标（int64 ← uint8）是否必须 cast 待定；候选 irgen 补 cast / 传播处转换 / 其他，用户拍板
- [ ] 2. **落地修复**：覆盖 var（build_ssa）与 let（SCCP let 求值）双路径，消除 `add 5 uint8, 1 int64` 非法形状
- [ ] 3. **恢复回归**：删 `test_number_narrow_boundary.kl` / `test_ssa_number_narrow.kl` 的 `UNSUPPORTED: true`，补 `-O2` RUN，SSA 期望更新为合法形状；三套全量回归绿

### 详细描述

---

<details>
<summary>📋 现象</summary>

`-O2`（SSA 管线）编译含 **uint/int 混种窄化**的代码时崩溃，`-O1` 正常：

```
koalac: src/parser/backend/isel.c:395: isel_lower_binary: Assertion `insn->flags & 16' failed.
koala: 'koalac' killed by signal 6
```

即 `ASSERT(INLINED)`（flags bit 16）。双常量二元指令既未被折叠、也未带 INLINED
标记，存活到 isel 撞断言。2026-12-27 用当前 build/debug 编译器复验仍崩。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
func let_uint() int64 {
    let w int64 = uint8(5)
    return w + 1
}
print(let_uint())
```

- `koala -c -O2 file.kl` → 崩溃（`add 5 uint8, 1 int64`）。
- `koala -c -O1 file.kl` → 正常，运行输出 `6`。
- var 形状同样崩：`var w int64 = uint8(5); return w + 1`。
- 崩溃命令亦可是 `koalac file.kl --ssa --isel`。

</details>

---

<details>
<summary>🔍 触发条件与崩溃机制</summary>

**触发条件是 uint/int 混种，不是位宽窄化**：同号窄化（`int8 → int64`）与 float
混宽（`float32 → float64`）SCCP 照折，掩盖同一非法 IR；混种对 SCCP 拒折
（`sccp_fold.c:320-324`），双常量无 INLINED 存活到 isel。

双路径 dump 实证：

- **var 路径**：`build_ssa`（`ssa.c` Phase 1，约 325-331）对非 CONST 标记 local 的
  单定义替换不做类型检查，`move %w int64, 5 uint8` 的边界被抹掉 → `add 5 uint8, 1 int64`。
- **let 路径**：`let w int64 = uint8(5)` 同样崩。build_ssa 阶段 let 还在（CONST 标记），
  **SCCP 的 let 求值/替换**把 `5 uint8` 原样代入 int64 运算，de-ssa 后同为
  `add 5 uint8, 1 int64`。此前「let 不崩」只因同号对被折叠。
- 内联只是第二来源（`pass_int64(uint8(5)) == 5`）；var 形状无内联也崩。

</details>

---

<details>
<summary>🔍 根源在 irgen</summary>

`--opt --dump=no-opt-ir` 实证：隐式数值宽化多数场景**不生成 cast**——let/var
初始化与再赋值、实参、`global_set`、`set_field`、`seq.set`、列表字面量元素、
`ret` 到 `T?` 均无 cast；仅 `return` 到非 optional 宽类型有 cast。

O1 靠 `is_number_type_change` 守卫（`const_copy_prop.c:1155/1232`）让混种不上
运算指令，VM 按操作码类型宽松取值兜住，并非真正处理了混种。

</details>

---

<details>
<summary>📌 已确认的语义边界</summary>

- `move` 是唯一允许 optional→T 的指令，optional 的基础类型也要与 T 兼容；
- `var x int64? = a`（int8→int64?）**不需要** cast，move 本身承担包装/宽化；
- **非 optional 目标（int64 ← uint8）是否必须 cast 待定**——这正是崩溃形状，
  方案由用户定夺后再落地。

isel 的 INLINED 机制：双常量本身合法（内联/展开克隆指令带 INLINED，溢出/除零
留运行时，`isel.c:394-399` 把左常量装入寄存器兜底），问题仅在**两侧类型不一致**。

</details>

### 修复方案

---

<details>
<summary>🔧 候选方案（待拍板）</summary>

- **irgen 补 cast**：隐式数值宽化处统一生成 cast，从源头保证类型边界；
- **传播处转换**：build_ssa / SCCP let 求值在跨数值类型替换时补转换或拒折；
- **其他**：由用户定夺。

**不可取**：给 SSA 产物补打 INLINED——两侧类型仍不一致，可能静默算错。
isel 断言应继续当非法形状的哨兵。

</details>

---

<details>
<summary>🧪 关联用例（当前 UNSUPPORTED）</summary>

- `test/test-run/test_number_narrow_boundary.kl`：运行期值 + 崩溃命令，8 个形状
  （let/var × int/uint、内联实参/返回、float、同号）。
- `test/test-ir/test_ssa_number_narrow.kl`：双路径 IR 形状对拍（OPT/SSA prefix）。

两用例置 `UNSUPPORTED: true`（缺陷基线不能算 pass）。修复后删该行、补 `-O2` RUN、
把 SSA 期望更新为合法形状即可恢复回归。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](done/issue-gh-166.md) 项 4（2026-12-27 用户裁定拆出本单独立跟踪，
  伞形单对齐工作收尾关闭）。
- 原 gh-164 项 A（已并入 gh-166，superseded）。

</details>
