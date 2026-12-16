# 159. `str.isalnum/isalpha/isdigit/islower/isupper/isspace` 为 ASCII-only，与 Python Unicode 语义不一致

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [ ] 修复：六个分类方法按字节做 ASCII 范围检查，中文/全角/上标数字等 Unicode 字符一律返回 false
- [ ] 修复：`islower/isupper` 的第二处语义差异——Python 忽略无大小写字符（数字/空格/标点），koala 要求全部字节都是小写/大写字母
- [ ] 新增回归测试：Unicode 分类矩阵 + 混合字符串 islower/isupper 语义

---

### 详细描述

---

<details>
<summary>🔍 现象</summary>

koala 的 `str.isalnum()` 对中文返回 false，而 Python 返回 True。排查发现六个分类方法（`isalnum` / `isalpha` / `isdigit` / `islower` / `isupper` / `isspace`）全部按字节做 ASCII 范围检查，对任何非 ASCII 字符一律判否。发现于 GC 文档校验脚本：用 `c.isalnum()` 过滤 GitHub 锚点字符时把中文全部误删。

</details>

<details>
<summary>🧪 最小复现</summary>

```koala
print("中".isalnum())     # koala: false   Python: True
print("abc123".islower()) # koala: false   Python: True
```

</details>

<details>
<summary>📋 对照矩阵（两边均已实测）</summary>

koala 实测（`koala /tmp/check_isx.kl`）vs Python 3 实测（`str` 同名方法）：

| 输入 | 方法 | koala | Python |
|---|---|---|---|
| `"中"` | isalnum / isalpha | **false** | **True** |
| `"文abc"` | isalnum / isalpha | **false** | **True** |
| `"文abc"` | islower | **false** | **True** |
| `"１２３"`（全角） | isalnum / isdigit | **false** | **True** |
| `"²"`（上标二） | isalnum / isdigit | **false** | **True** |
| `"abc123"` | islower | **false** | **True** |
| `"a b"` | islower | **false** | **True** |
| `"ABC123"` | isupper | **false** | **True** |
| `"a"` / `"1"` / `" "` / `"_"` / `""` | 各方法 | 一致 | 一致 |

纯 ASCII 单类别输入两边一致；差异集中在：① 非 ASCII 字符；② 混合字符串的 `islower/isupper`（Python 语义是「所有**有大小写的**字符均为小写/大写，且至少存在一个这样的字符」，数字、空格、标点、中文等 uncased 字符被忽略）。

另注：`isspace` 对全角空格 `"\u3000"` 等 Unicode 空白预计同样不一致（Python True / koala false），未单独实测。

</details>

<details>
<summary>🧭 根因</summary>

`src/objects/strobj.c` 六个实现全部逐字节做 ASCII 范围比较，未做 UTF-8 解码，更未查 Unicode 类别：

| 方法 | 位置 | 现状 |
|---|---|---|
| `_str_isdigit` | 约 828 行 | 逐字节 `'0'..'9'` |
| `_str_isalpha` | 约 845 行 | 逐字节 `A-Z a-z` |
| `_str_isalnum` | 约 862 行 | 逐字节 `0-9 A-Z a-z` |
| `_str_isspace` | 约 880 行 | 逐字节六个 ASCII 空白 |
| `_str_islower` | 约 898 行 | 要求**全部**字节为 `a-z` |
| `_str_isupper` | 约 915 行 | 要求**全部**字节为 `A-Z` |

`islower/isupper` 除 Unicode 问题外，还缺「忽略 uncased 字符 + 至少一个 cased 字符」的语义。

</details>

<details>
<summary>💥 影响</summary>

- koala 的 str 方法集整体对标 Python，用户按 Python 直觉使用会在中文/全角输入上得到错误结果；
- 中文文本处理（分词前校验、标识符判断、锚点/_slug 生成等）全部失真；
- 纯 ASCII 场景不受影响。

</details>

---

### 修复方案

---

<details>
<summary>🛠️ 建议修复策略</summary>

1. 引入 UTF-8 解码 + Unicode 类别查询（自带精简类别表，或复用项目已有 Unicode 设施；不引入未确认的第三方依赖）；
2. `isalnum` = 所有码点属于 Letter/Number 类别；`isalpha` = 全部 Letter；`isdigit` = 全部 Numeric digit（含全角、上标）；`isspace` = 全部 Unicode 空白；
3. `islower/isupper` 改为 Python 语义：忽略 uncased 码点，要求至少一个 cased 且全部 cased 为小写/大写；
4. 空串仍返回 false（现状与 Python 一致，保留）；
5. 若短期不做全量 Unicode，至少在文档中明确 ASCII-only 边界，并修正 `islower/isupper` 的混合字符串语义（不依赖 Unicode 表也能修）。

</details>

<details>
<summary>✅ 建议新增测试</summary>

- `test-run/test_str_isx_unicode.kl`：覆盖上表全部矩阵（中文、全角数字、上标、混合大小写、空串、纯 ASCII）；
- `islower/isupper` 专项：`"abc123"`、`"a b"`、`"ABC123"`、`"123"`（无 cased，应为 false）、`"文"`（uncased，应为 false）。

（按规则等待明确指令后再新增。）

</details>
