# 添加 fs / os API 时发现的编译器与工具问题（7 项）

← 返回 [问题列表](issues.summary.md)

- [ ] 部分修复（3/7）：`list.sort()`、`in` 优先级（2026-12-31）、关键字误用诊断（2026-12-31）已修；余 4 项暂不处理（2026-12-31 决定，第 6 项已随文档迁移作废）

> 来源：`docs/Koala_TODO.md` §38（2026-11-01，to discuss）

---

### 详细描述

<details>
<summary><b>1️⃣ ✅ `in` 的优先级低于 `||` / `&&`（已修，2026-12-31）</b></summary>

`koala.y` 中 `in_expr` 原是 `expr` 顶层的 `or_expr IN or_expr`，所以 `a || "/" in s` 解析成 `(a || "/") in s` 并类型检查失败。

**修法**：`in_expr` 挪到比较层（`relation_expr` 与 `shift_expr` 之间，操作数 `shift_expr`），即紧于 `==` / `&` / `|` / `&&` / `||` / `??`。`a || "/" in s` 现为 `a || ("/" in s)`，`x in s == true` 为 `(x in s) == true`（左结合，与其它比较一致）。已去掉 `std/fs/path.kl` 与 `koala/sqlite3/connection.kl` 两处绕过。注意与 Python 不同：Python 中 `in` 与 `<` 同级，这里 `in` 比 `<` / `>` 更紧，`a < b in c` 解析为 `a < (b in c)`（2027-01-01 复核确认，文法注释已写明）。回归：`test/test-ut/test_in_precedence.kl`（JIT / 解释器双 RUN）、`test/test-kl/test_in_rel_precedence.kl`（锁定 `in` 紧于 `<`）；全量 lit（2027-01-01 复核）762 项：759 通过、3 不支持、0 失败（`test_class_index.kl` 随 #110 修复重新启用），此前失败的 `test_ssa_optional_coalesce.kl`（gh-163）本次亦通过。

</details>

<details>
<summary><b>2️⃣ 编译错误没有诊断信息</b></summary>

方法里的 `if new_name.empty() || "/" in new_name || "\\" in new_name { ... }` 只打印 "koala: compilation failed"；更短的 `x.empty() || "/" in s` 会报 "argument type mismatch for operator '||'"。

说明某条错误路径**没有调用 `kl_error`**。

</details>

<details>
<summary><b>3️⃣ ✅ 关键字被用作名字（已修，2026-12-31）</b></summary>

`let link = "..."` 曾只报 "expected an identifier."（外加级联错误）。

**修法**：`koala.y` 新增 `keyword_text()`（保留字 token → 源码拼写），`LET error` / `VAR error` 产生式查 `ps->err_token`（yyerror 记录的出错 lookahead），命中关键字时报 `'link' is a keyword and cannot be used as an identifier.`，否则保留原消息。2027-01-01 补齐类型关键字（int / str / list / dict / bool / range 等）；别名（int/int64、uint/uint64、float/float64）通过词法 `tok_text` + yyerror 快照 `err_text` 报**实际源码拼写**（`keyword_name()`）。回归：`test/test-kl/test_keyword_as_name.kl`（含 `let int` / `var str` / `let int64`）。

</details>

<details>
<summary><b>4️⃣ `tools/kl-doc.py` 锚点冲突</b></summary>

`Stat` 类与 `stat` 函数在 `docs/std_fs_api.md` 里都得到锚点 `#stat`（锚点是小写化名字），页内链接互相冲突。

</details>

<details>
<summary><b>5️⃣ SIGPIPE 在两处被忽略</b></summary>

`os_native_lib_init` 与 `socket_native_lib_init` 都调用 `signal(SIGPIPE, SIG_IGN)`；无害，但可以合并成运行期启动时的一次调用。`os.run` / `os.system` 的子进程会恢复默认行为（`init_spawn_attr`，§28）。

</details>

<details>
<summary><b>6️⃣ §25.4 内容过时</b></summary>

§25.4 说网络领域是空的，但 `std/socket` 已存在。

</details>

<details>
<summary><b>7️⃣ ✅ `list.sort()` 已修复（2026-11-08）</b></summary>

曾以 "func 'list::sort' is not implemented!" panic（2026-11-01 在 `fs.glob` 中发现）。运行时现在有 `_list_sort`（`src/objects/listobj.c`）：对 list 的 `TValue` 做稳定的自底向上归并排序，签名 `sort(reverse = false)`，排序通过 `SLOT_LT`（`__lt__`），因此用户类可排序。

`fs.glob` 本身仍按 `walk` 顺序返回 `**` 匹配（现已作为其契约记录，不再是缺 `sort` 的症状）；需要严格顺序的调用方对结果调 `sort()`。

测试：`test/test-run/test_list_sort.kl`、`test/test-ut/test_list_sort.kl`。

</details>

---

### 修复方案

<details>
<summary><b>🛠 处理记录（2026-12-31：只做第 1、3 项，其余暂不处理）</b></summary>

- ✅ 第 1 项：`in` 已提到比较层（见上），两处绕过已去除。
- ⏸ 第 2 项：驱动层兜底已删（commit `f4264323`）、信号死亡已有诊断；根因需先复现，且与 issue-129 / 96 / 106 症状重叠，并入跟踪。
- ✅ 第 3 项：关键字误用诊断已落地（见上）。
- ⏸ 第 4 项：锚点冲突仍在（`tools/kl-doc.py` 纯小写化名字），暂不处理。
- ⏸ 第 5 项：`signal(SIGPIPE, SIG_IGN)` 幂等、两处调用无害；"加载模块时才忽略"比"启动时无条件忽略"对嵌入宿主更保守，倾向维持现状。
- ❌ 第 6 项：作废——`docs/Koala_TODO.md` 已整体删除（commit `f0de2092`），且删除前 §25.4 已更新。

</details>

<details>
<summary><b>📌 开列（`list.sort` 之后仍缺）</b></summary>

- `sort_by(cmp)`
- `key=`

</details>