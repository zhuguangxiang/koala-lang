# 137. 窄浮点字面量下溢静默变 0（bfloat16 / float16 / float32）

← 返回 [问题列表](issues.summary.md)

- [ ] 待讨论：下溢要不要报错 / 警告，还是保持 C 的静默行为；cast 与字面量规则是否统一

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

bf16 字面量溢出检查（`float_round_overflows`）只拦「有限值舍入成 inf」；反方向的下溢不拦：非零字面量舍入到窄浮点格式后变成 0，静默通过。float16 / float32 同样。

```
let a bfloat16 = 1.0e-45   // 编译通过，a == 0
let b float16 = 1.0e-10    // 0
let c float32 = 1.0e-50    // 0
```

与 C 的浮点常量转换行为一致（C 只要求诊断溢出，下溢是实现定义）。

但**常量 cast 是另一套规则**：`bfloat16(1.0e-45)` 报 `constant float overflow in cast`（`opt/const_copy_prop.c` 的 float→float 检查对任何精度损失都报错，含下溢）。同一个值，写 `let` 静默变 0，写 cast 报错，两边不一致。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```
func main() {
    let a bfloat16 = 1.0e-45
    print(float64(a))    // 0，无任何诊断
}
```

</details>

<details>
<summary><b>🧭 边界</b></summary>

- bf16 最小非规格化数约 9.18e-41：`let d bfloat16 = 9.2e-41` 舍入到 9.1835e-41，非 0，不应报错。
- 字面量直接写 `0.0` 不受影响；`1.0e-400` 这类 float64 本身就下溢的写法是另一回事。
- 溢出检查的三个入口（irgen 字面量、const 窄化、参数默认值）若收紧下溢，需同步覆盖。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法（待讨论）</b></summary>

三个选项：

1. **与溢出对称报错**：非零有限值舍入成 0 时报 `float literal underflow: value rounds to zero in <type>`，检查点与 `float_round_overflows` 相同。
2. **只给 warning**，不阻断编译。
3. **保持现状**（与 C 一致），在文档写明；但需要解释与常量 cast 报错的不一致。

若选 1 / 2，cast 侧是否放宽到「只拦溢出和变 0」也一并讨论（现状 cast 连 3.14 → bf16 的正常舍入都拦）。

</details>