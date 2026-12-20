# 79. `bfloat16` 无法构造

→ [返回索引](../issues.summary.md)

- [x] 已修复并关闭（2026-12-20）：构造下降已随 irgen 重写落地，cast / 字面量推断 / 比较 / max-min 均有回归覆盖；test_bfloat16 11/11（JIT 开/关），lit 720/720

> 来源：`docs/Koala_TODO.md` §74（2026-11-07，to fix）

---

### 详细描述

<details>
<summary><b>🔁 最小复现</b></summary>

```kl
func main() {
    print(bfloat16(1.5))
}
```

```text
irgen.c:912: Not Yet Implemented
koala: compilation failed
```

出问题的行是 `emit_type_call` 的最后一个分支。`bfloat16(float64(1.5))` 同样失败。

</details>

<details>
<summary><b>📌 连带影响</b></summary>

`bfloat16` 自 §66 起声明了 `Comparable`，但它的比较方法与 `max` **没有任何测试**。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施（随编译器演进修复，2026-12-20 核实）</b></summary>

- `emit_type_call` 的旧 NYI 分支已随 irgen 重写消失（现 `src/parser/irgen.c`）；`bfloat16(1.5)` / `bfloat16(float64(1.5))` 正常编译运行（JIT 开/关）。
- 构造覆盖：`test_cast_bfloat16.kl`（f64/f32/f16/int/uint ↔ bf16、RNE 舍入、inf/nan、饱和）、`test_bfloat16_literal.kl`（字面量推断、const、默认参数、union）。

</details>

<details>
<summary><b>✅ 比较与 max 核实（2026-12-20，连带项「没有任何测试」已过时）</b></summary>

- 实测 6 个比较符、自比较、`max`/`min`、const 折叠比较全部正确，JIT 开/关一致。
- 测试已存在：`test/test-ut/test_bfloat16.kl` 含 `test_ut_bf16_compare`（lt/le/gt/ge/eq/ne，typed 参数保证运行时执行）与 `test_ut_bf16_max_min`（字面量 + 运行时两路），11/11 通过，在 lit 套件内（720/720）。

</details>