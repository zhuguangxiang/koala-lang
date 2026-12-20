# 5. `-e` 模式下模块名显示为临时文件名

← 返回 [问题列表](../issues.summary.md)

- [x] 确认已修：`-e`/stdin 源码经 `--display-name` 机制显示为 `<string>`/`<stdin>`（Python 风格，与建议的 `__main__` 语义等价），不再出现临时文件名（2026-12-20 验证）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`-e` 模式下模块名显示为临时文件名。（原记录仅此一句，无进一步描述。）

</details>

<details>
<summary><b>✅ 验证（2026-12-20，debug 构建）</b></summary>

`src/koala.c` 把 `-e`/stdin 源码写入临时文件，但向 koalac 传 `--display-name=<string>`/`<stdin>`（与 `-e` 同批引入，commit 4ccebe85），各显示面均用 display name：

| 显示面 | 实测 |
|---|---|
| 编译诊断 | `<string>:1:7: error: ...` |
| 运行时 traceback | `File "<string>", line 1, in main` |
| 调试器停下点 | `> main() <string>:1` |
| stdin traceback | `File "<stdin>", line 2` |

`--dump=ir/code` 输出不含模块文件名。未发现临时文件名（`src-XXXXXX.kl`）泄漏。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修法</b></summary>

显示为 `__main__`。

</details>

<details>
<summary><b>✅ 实际解决方式</b></summary>

已由 `--display-name` 机制解决（显示 `<string>`/`<stdin>`，Python 风格），无需额外代码改动。`test/parse_args.test` Case 21/22 已锁定编译诊断与 stdin traceback；2026-12-20 新增 Case 24（`-e` panic traceback 断言 `File "<string>"` 且全文不含 `src-`）。

</details>