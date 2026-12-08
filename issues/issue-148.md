# 148. `koalac --write-klc` 不带 `--cgen` 静默产出空 klc：运行 rc=0 无输出

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复（已实证）：`koalac --write-klc -o out.klc in.kl` 生成的 klc 无字节码，`koala out.klc` 静默 rc=0 无输出；须显式加 `--cgen` 才生成可运行代码；拟 `--write-klc` 隐含 `--cgen` 或在无代码生成时报错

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

- [ ] 方案 A（推荐）：`--write-klc` 隐含开启 `--cgen`（写 klc 必然需要代码），
  与 `koala` 内部 compile 行为一致，消除陷阱。
- [ ] 方案 B：保持 flag 独立，但在 `--write-klc` 且未生成任何字节码时**报错或告警**
  （非零退出），避免静默空壳。
- [ ] 方案 C：仅改帮助文本，注明 `--write-klc` 需配合 `--cgen`（最小改动，但仍易踩坑）。
- [ ] 回归：新增 lit 用例覆盖 `koalac --write-klc`（隐含 cgen 后）产物可运行且输出正确。

</details>