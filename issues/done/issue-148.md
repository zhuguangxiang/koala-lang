# 148. `koalac --write-klc` 不带 `--cgen` 静默产出空 klc：运行 rc=0 无输出

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（方案 A，2026-12-20）：`--write-klc` 隐含完整代码生成管线（genir/opt/isel/lsra/cgen，与 `--cgen` 一致），帮助文本注明 `(implies --cgen)`；新增 lit 用例 `test_write_klc_implies_cgen.kl`

---

### 详细描述

<details>
<summary><b>📌 现象</b></summary>

- 按帮助文本「`--write-klc` Write the compiled output to a .klc file」直觉使用
  `koalac --write-klc -o out.klc in.kl`，得到的 klc 只有 ~75–81 字节（空模块），
  `koala out.klc` **rc=0 且无任何输出**，不报错。
- 必须额外加 `--cgen`（代码生成）才会把字节码写进 klc。`--fusion` 单独加无效。
- `koala` 直接跑 `.kl` 正常，因为其内部 compile 固定传 `--cgen --fusion --tail-call
  [--inline]`（见 `src/koala.c` 的 `compile()`），掩盖了独立 `koalac` 的陷阱。

</details>

<details>
<summary><b>🔬 最小复现</b></summary>

```bash
printf 'func main() {\n    print(42)\n}\n' > mini.kl
koalac --write-klc -o mini.klc mini.kl
koala mini.klc            # 期望 42，实际无输出，rc=0
```

实测各 flag 组合（release）：

| flags | klc 字节 | `koala` 输出 |
|---|---:|---|
| `--write-klc` | 75 | 空 |
| `--write-klc --cgen` | 197 | `42` |
| `--write-klc --fusion` | 75 | 空 |
| `--write-klc --cgen --fusion` | 197 | `42` |

关键开关是 **`--cgen`**，不是 `--fusion`。

</details>

<details>
<summary><b>🧭 根因</b></summary>

- `--write-klc` 只负责「把已生成的编译产物序列化」，不触发代码生成；未开 `--cgen`
  时模块没有字节码，写出的 klc 是空壳，加载后 `m->main` 无代码可跑，静默返回。
- 帮助文本未说明 `--write-klc` 依赖 `--cgen`，也无「未生成代码」的告警/报错。

</details>

---

### 修复方案

<details>
<summary><b>🛠 候选方案（待讨论）</b></summary>

- [x] 方案 A（推荐，已采纳）：`--write-klc` 隐含开启 `--cgen`（写 klc 必然需要代码），
  与 `koala` 内部 compile 行为一致，消除陷阱。
- [x] 方案 B：未采纳（选 A；隐含代码生成后不再产出空壳）。
- [x] 方案 C：未单独采纳（选 A），帮助文本已同步注明 `(implies --cgen)`。
- [x] 回归：新增 `test/test-run/test_write_klc_implies_cgen.kl`（仅 `--write-klc`，产物可运行输出 42）。

</details>

<details>
<summary><b>✅ 已实施修复与验证</b></summary>

2026-12-20：`src/parser/koalac.c` 的 `--write-klc`（case 9）镜像 `--cgen`（case 5）开启 genir/opt/isel/lsra/cgen 后再置 `enable_write_klc`；`--ssa` 组合与 `--cgen` 现有顺序语义一致。实测 `koalac --write-klc -o out.klc in.kl && koala out.klc` 输出 42。既有 RUN 行均带 `--cgen --write-klc`，无回归风险；全库构建脚本无「不带 --cgen 的 --write-klc」用法。debug/release/ASan lit 各 727/727 + C 16/16/15 全过。

</details>