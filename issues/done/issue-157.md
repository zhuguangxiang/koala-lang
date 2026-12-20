# 157. `pkg1_native` 用 `%s` 打印 str：参数是子串时会多输出父字符串的内容

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复：`pkg1_native_impl.c` 的 `swim` 把 `%s` 改为 `%.*s` + `STR_LEN`（2026-12-20）
- [x] 已补：`test/test-run/test_pkg_4.kl` 子串用例（`"abcdef"[1:3]` → `<bc is swimming, age 3>`）

> 来源：评审第 1.5 步（去掉临时 `str`）改动时发现（2026-12-10），属于已有代码的问题，不是这次改动引入的。

---

### 详细描述

<details>
<summary><b>🐞 现象</b></summary>

`test/test_pkg/pkg1_native/pkg1_native_impl.c` 的 `foo_swim_func` 把脚本传来的 `str` 直接当 C 字符串用：

```c
char *_name = STR_BUF(to_obj(name));
Object *s = kl_new_fmt_str("<%s is swimming, age %d>", _name, _age);
```

子串和父字符串共用同一块数据，子串的结尾处没有 `\0`，所以 `%s` 会一直读到父字符串的末尾。传 `"abcdef"[1:3]`（即 `bc`）时，结果是 `<bcdef is swimming, age 3>`。

</details>

<summary><b>🔍 根因初步分析</b></summary>

`STR_BUF(s)` 只是数据起点，长度在 `STR_LEN(s)` 里。`src/objects/strobj.c` 的 `kl_new_nstr` 现在多分配一个字节放 `\0`，那是给现有 C 调用者的临时措施，注释里写明要等没有调用者依赖后再去掉。按 `\0` 读取的调用点都要改成按长度读取。

</details>

<details>
<summary><b>🧪 最小复现示例</b></summary>

用子串调用 `swim` 时复现（函数的调用方式以测试包的 lit 用例为准）：

```kl
var s = "abcdef"
print(pkg1.swim(s[1:3], 3))
```

预期输出 `<bc is swimming, age 3>`，有缺陷时输出 `<bcdef is swimming, age 3>`。

</details>

<details>
<summary><b>📌 影响范围</b></summary>

只影响 `pkg1_native` 这个测试包的 `swim`，运行时代码里没有发现同样的写法。它是测试用的示例代码，但会被当作 native 库的参考写法。

</details>

<details>
<summary><b>💡 建议新增的测试用例</b></summary>

在 `pkg1_native` 的 lit 用例里加一行，用子串作为 `name` 调用 `swim`，`CHECK` 输出只包含子串的内容。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修复策略</b></summary>

`%s` 改为 `%.*s`，参数写成 `STR_LEN(to_obj(name)), STR_BUF(to_obj(name))`。如果去掉 `kl_new_nstr` 末尾的 `\0`（新的分配器不保证有 `\0`），这一步必须先完成。

</details>

<details>
<summary><b>✅ 已实施修复与验证</b></summary>

2026-12-20：`foo_swim_func` 改为 `kl_new_fmt_str("<%.*s is swimming, age %d>", (int)STR_LEN(_name), STR_BUF(_name), _age)`（`buf_write_vfmt` 走 `vsnprintf`，天然支持 `%.*s`）；重编 `libpkg1_native.so`。`test_pkg_4.kl` 增子串用例，实测输出 `<bc is swimming, age 3>`。debug/release/ASan lit 各 727/727 + C 16/16/15 全过。

</details>
