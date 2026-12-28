# 78. 窄浮点类型的常量比较在后端失败

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-11-14，commit `6cdd2181` "feat:inlne&jit"）—— `isel_lower_binary` 的 `c1 && c2` 分支由 `UNREACHABLE()` 改为 `lower_const` 物化左操作数后退回 reg 路径，即原建议的第二种策略；2026-12-28 复核全部复现形态与执行路径通过

> 来源：`docs/Koala_TODO.md` §73（2026-11-07，to fix）

---

### 详细描述

<details>
<summary><b>🔁 最小复现</b></summary>

```kl
func main() {
    let a = float32(1.5)
    let b = float32(2.5)
    print(a < b)
}
```

修复前：

```text
isel.c:317: Why goes here?
koala: compilation failed
```

修复后输出 `true`。

</details>

<details>
<summary><b>🔍 影响范围（原记录）</b></summary>

- `float32(1.5) > 1.0`、`a > 1.0`，以及同样代码换成 `float16`，**都同样失败**。
- `a == b` 与 `a + b` 可以编译。
- `int8` 没有此问题。
- **与窄类型是否声明 `Comparable` 无关**（§66）：去掉声明后仍同样失败。

</details>

<details>
<summary><b>🧠 根因（已验证）</b></summary>

原推断正确：出问题的行是 `isel_lower_binary` 的 `c1 && c2` 分支，即**两个操作数都是常量**时到达 `UNREACHABLE()`（"Why goes here?" 文案来自 `include/common/common.h` 的 UNREACHABLE 宏，非 isel.c 字面量）。内联使常量实参在比较点仍为常量，窄浮点无对应常量比较下降，直接 abort。

</details>

<details>
<summary><b>✅ 复核验证（2026-12-28，debug 构建实测）</b></summary>

| 形态 | 结果 |
|---|---|
| `float32` `a < b`（最小复现） | `true` |
| `float32(1.5) > 1.0` / `a > 1.0` / `a == float32(1.5)` / `a + float32(1.0)` | `true` / `true` / `true` / `2.5` |
| `float16` 同形态 / `bfloat16` 同形态 | 全部 `true` |
| `int8` 对照 | `true` |

执行路径全覆盖：默认（JIT + inline）、`KOALA_JIT=0`、`-O`（SSA）、`-O --no-jit`、`--no-inline`、AOT（`koala -c` 产 `.klc` 后运行）均输出 `true`。

测试覆盖：`test/test-run/test_number.kl:100` `less_f32(float32(1.5), float32(2.5))` 经内联后正是 `c1 && c2` 常量比较路径（`ASSERT(INLINED)` 分支）的回归覆盖。**直接比较形态（main 内两个窄浮点常量直接 `<`/`>`，不经函数调用）暂无专名用例**，建议后续补 `test_narrow_float_const_cmp.kl`（新增测试待用户指令）。

注：`test_number_narrow_boundary.kl` 的 UNSUPPORTED 是 gh-166 项 4（uint/int kind 混合在 -O2 的 `isel.c:395 ASSERT(INLINED)`），与本单无关。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施（commit `6cdd2181`，2026-11-14）</b></summary>

原建议两种策略中采用第二种「退回非常量路径」：

```c
if (c1 && c2) {
    ASSERT(insn->flags & KLR_INSN_FLAGS_INLINED);
    KlrValue *v = lower_const(insn, (KlrConst *)lhs);
    set_operand_at(insn, 0, v);
    lhs = v;
    c1 = 0;
}
```

左常量物化为寄存器后走 reg-op 路径，不再 abort；`ASSERT(INLINED)` 约束该分支只出现在内联场景（非内联时前端常量折叠已先行消解双常量）。现位于 `src/parser/backend/isel.c:394`（文件已随 backend 重构迁移）。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-07 记录于 `docs/Koala_TODO.md` §73。2026-11-14 随 `6cdd2181`（feat:inlne&jit）修复，当时未同步本单。2026-12-28 复核确认：根因推断属实、全部形态与路径通过，归档至 `done/`，GitHub #55 关闭。

</details>