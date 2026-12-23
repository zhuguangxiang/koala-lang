# gh-148. 词法器把 +/- 吞进数字字面量：无空格 1+1 解析失败

→ [返回索引](issues.summary.md)

- [ ] 修复词法器符号前缀（方案已给出，等待确认后实施）

---

### 详细描述

<details>
<summary>📋 现象与最小复现</summary>

`koala -e 'print(1+1)'` 报 `<string>:1:8: error: expected an expr list or ')'`（.kl 文件同样失败，解释器/JIT/-e 共用词法器）。对照：

| 输入 | 结果 |
|---|---|
| `print(1+1)` / `print(1-1)` | 解析失败 |
| `print(1 + 1)` / `print(1+ 1)` | 正常输出 2 |
| `print(1 +1)` | 解析失败（符号后无空格即触发） |
| `print(2*3)` | 正常（`*` 不是符号字符） |

**最小复现**：`koala -e 'print(1+1)'`（失败）vs `koala -e 'print(1 + 1)'`（输出 2）。

**触发条件**：二元 `+`/`-` 后**紧跟数字且无空格**，如 `a+1`、`x-1`、`1.5+2.5`。现有代码库均带空格书写，故未暴露。

</details>

<details>
<summary>🔍 根因</summary>

`src/parser/koala.l` 五条数字字面量规则全部带 `[+-]?` 前缀（382 二进制 / 386 八进制 / 390 十六进制 / 398 浮点 / 402 十进制）。flex 最长匹配把二元运算符吞进下一个「带符号字面量」：`1+1` 切成 `INT(1)` `INT(+1)` 两个相邻字面量，调用实参列表处报 `expected an expr list or ')'`。

语法层**已有**一元 +/- 规则（`koala.y:3518` `'+' unary_expr`、3523 `'-' unary_expr`），词法层的符号前缀冗余且有害。

**发现场景**：gh-146 步骤 4.1 验证期间用 `koala -e` 提取 compile_commands 时偶然发现，与 GC 改动无关（既有缺陷）。

</details>

---

### 修复方案

<details>
<summary>🛠 建议修复策略（待确认）</summary>

1. 删除五条规则的 `[+-]?` 前缀（**保留**浮点指数内部 `[eE][+-]?`）；符号交给语法层一元规则。
2. 清理 `parse_decimal_int_literal`（koala.l:72–110）的 `negative`/符号分支与 50–58 行的符号剥离；`ps->sign` 无符号标记逻辑随之简化。
3. **INT64_MIN 特例迁移**：现在 `-9223372036854775808` 在词法内特判（97–98 行，strtoull 溢出后取负）。删前缀后 `9223372036854775808` 裸字面量超 INT64_MAX，须在一元负号/常量折叠路径保留该特例（或编译期特判），否则最小负数写法回归。
4. 无符号字面量语义（`ps->sign = 0` 标记，> INT64_MAX 走 strtoull）需确认一元负号作用其上的行为与现状一致。

</details>

<details>
<summary>🧪 建议新增测试</summary>

- lit：`print(1+1)`、`print(1-1)`、`var a = 1+1`、`a-1`、`0x1+0x2`、`1.5+2.5`、`1e3+1`、`-9223372036854775808` 边界、`18446744073709551615`（UINT64_MAX）无符号语义。
- C 白盒（如可行）：词法 token 序列断言 `1+1` → `INT` `+` `INT` 三 token。
- 三套全量回归（现有代码全带空格，预期零影响）。

</details>

<details>
<summary>🔗 关联</summary>

- GitHub: zhuguangxiang/koala-lang#148。
- 发现于 gh-146 步骤 4.1 验证（2026-12-22），与 CMS 改动无关。

</details>