# gh-170. nil 守卫内的 x! 告警口径不一致：-O1 报 forced unwrap of a nil value，-O2 不报

← 返回 [问题列表](../issues.summary.md)

- [x] 定案：**方向 A**（对齐 -O1，死块也报），与 gh-166 项 6 一并拍板（2026-12-27）；默认构建是 -O1，告警口径不应随优化强度变化，只动 SCCP 侧
- [x] 实现：随 gh-166 项 6 的 `sccp_diagnose_dead_blocks`（影子上下文死块诊断）一并落地，死块 nil unwrap 告警在 -O2 也报，与 -O1 一致
- [x] 回归：`test/test-run/test_nil_guard_warn_parity.kl` 默认 / `-O2` 双 RUN 断言 3 条 forced-unwrap 告警一致，覆盖 `str?`、可选函数、`if x == nil { return }` 早退（✅ 2026-12-27，test-debug 777/774/3 unsupported/18 ctest 全绿）

### 详细描述

---

<details>
<summary>📋 现象</summary>

nil 守卫内的强制 unwrap（`x!`），`-O1` 仍报编译期告警，`-O2` 不报：

```
warning: forced unwrap ('!') of a nil value
```

该分支已被 `if x != nil` 守住，运行时不可达，告警是噪声。两条路径口径不一致。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```koala
type IntFn = func(int) int
func twice(v int) int { return v * 2 }

func f_guard() {
    let a IntFn? = nil
    if a != nil { print(a!(6)) }
}

func s_guard() {
    let x str? = nil
    if x != nil { print(x!) }
}

f_guard()
s_guard()
```

- `koala x.kl`（-O1）：两处 `forced unwrap ('!') of a nil value` 告警
- `koala x.kl ++ -O2`：无该告警

不限于函数类型，`str?` 同样触发。两条路径都会报另一条
`bang operator applied on non-nullable variable`（narrowing 后 `!` 冗余），那条是一致的，
不在本单范围。

</details>

---

<details>
<summary>🔍 根因</summary>

- `-O1`：`src/klr/opt/const_copy_prop.c:549-559` 的 `is_nil_unwrap()` 在把 nil 常量往 unwrap cast
  传播时告警，**逐块扫描、不判可达性**，死块里的常量 nil 也照报。
- `-O2`：SCCP 只分析可达块（`sccp_diagnose` 只走 `bb->visited`），死块不诊断，故不报；
  `sccp_fold.c:640-643` 与 `ssa_copy_prop.c:48-51` 的告警点都在可达路径上。

与 [gh-166](issue-gh-166.md) 项 6 记录的「死分支常量**错误**诊断口径差异」同源，本单是**告警**侧。

</details>

### 修复方案

---

<details>
<summary>✅ 定案（方向 A，2026-12-27）</summary>

取**方向 A**（对齐 -O1，死块也报），与 gh-166 项 6 一并拍板：

- 默认构建是 -O1，告警口径不应随优化强度变化；只动 SCCP 侧，不必给 -O1 基准加可达性分析。
- 实现复用 gh-166 项 6 的 `sccp_diagnose_dead_blocks`（`src/klr/ssa/sccp.c`）：分析后用影子
  SCCPContext 拷贝可达格子、phi 置 BOTTOM、仅对死块求值到局部不动点再诊断，死块 nil unwrap
  告警随之在 -O2 也报。真实 ctx/rewrite 不动。
- 代价：守卫噪声告警（`if x != nil` 守住的死分支仍报 forced unwrap）一并搬到 -O2，仅告警不阻断，
  与 -O1 完全一致。方向 B（按可达性抑制）体验更好但要动 -O1 基准，未取。

回归见 `test/test-run/test_nil_guard_warn_parity.kl`（默认/-O2 双 RUN，3 条告警一致）。

</details>

---

<details>
<summary>🧪 建议测试</summary>

- `test/test-run/`：nil 守卫内 unwrap 的告警口径，默认 / `-O2` 双 RUN 断言一致（按定案方向写死有/无告警）；
- 覆盖 `str?` 与可选函数两种类型，以及守卫为 `if x == nil { return }` 的早退形状。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](issue-gh-166.md) 项 6（死分支诊断口径对齐）：错误侧同源差异，已一并定方向 A 并实现。
- 发现于 gh-166 项 3 补用例时（`let a IntFn? = nil; if a != nil { a!(6) }` 在 -O1 多报一条告警）。

</details>