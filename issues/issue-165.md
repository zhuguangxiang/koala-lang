# 165. no-inline 浮点 widening 保留窄 tag：打印格式 / typeof / nil-unwrap 与 inline 不一致

→ [返回索引](issues.summary.md)

- [x] 定位 no-inline 浮点打印格式差异的根因（print 快路径 / TValue 来源标记）
- [ ] 统一浮点打印格式，或确认取舍并文档化（用户决定：暂不处理）
- [ ] nil-unwrap 编译警告在非 inline 剖面的覆盖（暂不处理）
- [ ] no-inline 下 typeof / 调用结果类型 / `==` 比较受窄 tag 影响（issue-166 测试牵连，暂不处理）
- [ ] 新增对应 lit 回归用例（暂不处理）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`koala --debug`（编译剖面关 inline/fusion/tail-call + simple RA）与正常模式对比
test-run 子集（33 例），29 例输出一致，4 例存在差异：

| 用例 | 正常（inline） | no-inline |
| --- | --- | --- |
| test_cast_float | `3.140000104904175` | `3.14` |
| test_bfloat16_literal | `<class 'bfloat16'> 3.140625` | `<class 'bfloat16'> 3.1406` |
| test_const_unwrap | 编译警告 `forced unwrap ('!') of a nil value`（43:11） | 无警告 |
| test_const_unwrap_var_nil | 同上（8:11） | 无警告 |

**已在改动前的安装版 build 542 上用 `koala --no-inline` 完整复现全部 4 例差异**，
确认是存量问题，与本次 `--debug` 透传 / simple RA / `.klc` 名表改动无关。
差异变量是 inline（fusion 已排除：no-fusion+LSRA 与 fusion+LSRA 输出一致）。

</details>

<details>
<summary>🔍 现象补充：typeof 与类型比较（2026-12-19）</summary>

同一根因（widening cast 消除保留窄 tag）还波及 `typeof` 与类型比较，不止打印格式。
最小复现：

```
func f(n float32) float64 { return n }
func main() { print(typeof(f(3.14))) }
```

| 剖面 | `typeof(f(3.14))` |
| --- | --- |
| inline | `<class 'float64'>` |
| no-inline | `<class 'float32'>` |

安装版 0.529 no-inline 同样输出 float32（存量）。触发边界（no-inline）：仅
**参数 float32 → 返回 float64** 错误；int→float64、float64→float32、float32→float32
均正确；与实参字面量/变量、函数体 `return n` / `return float64(n)` 无关。

**修正下文根因块的一处探针结论**：原记「`typeof` 按声明类型 → float64」仅在
inline 剖面成立（常量折叠产出宽 tag）；no-inline 下 `kl_typeof` 从 native tag
还原动态类型（isel.c:1226），读到窄 tag float32，故 `typeof(f(3.14)) == float64`
在 no-inline 为 false。按手册「widened value keeps its own type at run time」，
no-inline 的 float32 才是文档语义，inline 的 float64 是折叠偏离方——与打印格式
差异同源同向。

</details>

<details>
<summary>🧪 最小复现</summary>

```
func f(n float32) float64 { return float64(n) }
func main() { print(f(3.14)) }
```

```
$ koala f32mini.kl              # 3.140000104904175
$ koala --no-inline f32mini.kl  # 3.14
```

值正确性探针（两剖面结果**完全一致**，值都是正确的 f64 扩展）：

```
func f(n float32) float64 { return float64(n) }
func main() { print(f(3.14) - 3.14); print(f(3.14) == 3.14) }
# 两剖面均输出：1.049041746803425e-07 / false
```

</details>

<details>
<summary>🧭 根因（已确认）</summary>

- ** widening cast 被 isel 消除，值保留窄 tag（文档语义）**：
  `isel.c:961 float_need_cast` 对 widening（dst 为更宽 IEEE float）返回 0，
  不发射 cast 指令。最小复现中 `f` 的字节码只剩 `ret r0`——直接返回
  f32 tag 的参数寄存器。语言手册 Integer Conversions 节明文规定：
  *"A widened value keeps its own type at run time"*。print 按**运行时 tag**
  格式化 → f32 最短往返 `3.14`、bf16 `3.1406`；`typeof` 按**声明类型**
  （探针：`typeof(f(3.14))` → `<class 'float64'>`），两者分派依据不同。
- **inline 剖面的常量折叠偏离了上述语义**：内联后 `cast 3.14f to f64`
  被折叠成真正的 f64 常量（f64 tag，`3.140000104904175`），print 走
  f64 全精度展开。**不一致的根源是折叠路径产出宽 tag 常量**，
  no-inline 才是文档行为。
- **nil-unwrap 警告**：诊断依赖 inline 后 const-prop 看到 nil 常量才触发；
  未内联的函数体内 `let x str? = nil; x!` 不产生警告。属诊断覆盖缺口。
- 处理状态：用户决定暂不处理（2026-12-19），继续调试器主线。

</details>

<details>
<summary>💥 影响</summary>

- 无错值、无崩溃，严重度低；但 `--debug` 剖面输出与正常模式在这 4 类场景
  不一致，不满足设计文档 §7 步骤 1「输出逐一对比、语义必须一致」的验收口径
  （值语义一致，显示/诊断不一致）。
- 正常模式（默认 inline）行为不受影响，全量 lit 预期不受影响。
- 存量 lit 用例的 CHECK 是子串匹配（`CHECK: 3.14` 同时匹配两种输出），
  故现有回归无法暴露该差异。
- **牵连 issue-166 回归**：`test/test-run/test_type_eq.kl` 用
  `func f(n float32) float64` 辅助函数，其 `typeof(f(3.14)) == float64` 在
  P3/P4（no-inline）前两项因窄 tag 失败（其余 14 项正确）。解耦：辅助函数改
  `func f(n float64) float64 { return n }`（无 widening），使 166 用例四剖面一致；
  float32→float64 场景留待本 issue 自己的用例。

</details>

---

### 修复方案

<details>
<summary>🛠️ 建议方案（待讨论）</summary>

1. **浮点打印统一**：定位 print 对 f32/bf16 来源值的格式化分派点，
   统一为「按目标类型精度打印」（f64 全展开）或「按来源精度最短往返」，
   两剖面取同一策略；需先确认哪种是期望语义（参考 Python：
   float32→float64 打印全展开）。
2. **nil-unwrap 警告前移**：把诊断从 inline+const-prop 阶段前移到
   irgen/前端对 `let x = nil; x!` 的直判，保证非 inline 剖面也覆盖。
3. **或接受现状**：文档化为 debug 剖面已知显示差异，`--debug` 对比扫描
   排除这 4 例；不改代码。

</details>

<details>
<summary>🧪 建议新增测试用例</summary>

- `test/test-run/test_float_print_profile.kl`：f32→f64 / bf16 打印，
  分别以 `koala %s` 与 `koala --no-inline %s` 跑，CHECK 精确匹配
  （用 `CHECK:` 整行锚定，避免子串匹配掩盖差异）。
- `test/test-run/test_nil_unwrap_warn_noinline.kl`：`--no-inline` 下
  `let x str? = nil; x!` 必须产生警告（filecheck 匹配 stderr）。

</details>