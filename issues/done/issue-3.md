# 3. `str` 没有 `find`

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-27）—— `str`/`bytes` 均补 `find`/`rfind`，为 `index`/`rindex` 别名，返回 -1、不抛异常

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

`t.find(s)` 报 `'find' is not found in class 'str'`，只有 `index`。其他语言习惯用 `find`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法（2026-12-27 已实施）</b></summary>

采用「别名」方案：`find`/`rfind` 与 `index`/`rindex` 同语义（返回 -1、不抛异常），只补 Python 习惯的名字，不改既有 `index` 行为（大量现有代码依赖 `== -1`）。Koala 全体 builtin 的 `index` 本就统一返回 -1，故 `str.find` ≈ Python `str.find`，有意不做 Python 的抛异常版。

- `libs/std/builtin/str.kl` / `bytes.kl`：新增 `find`/`rfind` 声明（@native，签名同 index/rindex）。
- `src/objects/strobj.c` / `bytesobj.c`：方法表把 `find`→`_str_index`/`_bytes_index`、`rfind`→`_str_rindex`/`_bytes_rindex`，复用现有实现，天然返回 -1。
- 新增 `test/test-run/test_find_rfind.kl`（str/bytes 命中/未命中/窗口，CHECK 全锚定，双 RUN）；三套回归 784 绿。
- bytes 的子序列查找仍走 `index_bytes`/`rindex_bytes`（本次未加 `find_bytes`，按需另议）。

</details>