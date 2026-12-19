# 177. 调试器 `l` 无法解析相对源码路径：预编译外模块列源码失败

← [返回索引](issues.summary.md)

- [x] 现象确认与最小复现（仅 cwd 相关，与 `-g` / debug 剖面无关）
- [x] 测试绕过：`test_debug_cross_module` 移除 `l` 命令与 CHECK，跨模块列源码暂无正向覆盖
- [ ] 修复未实施：方向待讨论（A 过渡 / C 终态，见下）

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`test_debug_cross_module` 改用预编译夹具（`test/build.sh` 加 `--debug`）后，调试器 `l` 输出：

```
(kldb) cannot open source file 'test_pkg/pkg_with/__pkg_with__.kl'
```

同一会话中断点（`b make` / `b 文件:行` / `b 模块:行`）、`p name`、`bt`、`c` 全部正常，仅 `l` 失败。

对照实验：同一条调试命令改从 `test/` 源码目录执行（相对路径恰好可解析），`l` 立刻正常输出 `47 ->     return Res(name)`。变量只有 cwd。

旧测试用覆盖层 RUN 行以绝对路径（`%S/...`）重编译包，lineinfo 存绝对路径，`fopen` 在任何 cwd 都成功——**掩盖了缺陷，而非缺陷不存在**。

</details>

<details>
<summary>🧪 最小复现</summary>

```sh
cd test && koala -c --debug --package-name=test_pkg/pkg_with test_pkg/pkg_with
cd /tmp && printf 'b make\nc\nl\nq\n' | \
  KOALA_PATH=<repo>/test:<repo>/libs/std/dist \
  koala --debug <repo>/test/test-run/test_debug_cross_module.kl
# → cannot open source file 'test_pkg/pkg_with/__pkg_with__.kl'
```

从 `test/` 目录执行同命令则 `l` 正常。lit 下必失败：`lit.cfg` 的 `test_exec_root = build_root/test`，RUN 命令 cwd 为 `build/debug/test`。

</details>

<details>
<summary>🧠 根因</summary>

数据流三环：

1. **编译期存什么**：`build.sh` 从 `test/` 以相对路径 `test_pkg/pkg_with` 编译；koalac 拼出的源文件路径原样经 `new_parser_state(pm, input, display_name)`（`koalac.c:542`）进入 parser，写入 lineinfo（`write_klc.c:601` `klc_add_lineinfo(..., loc->filename)`）。**.klc 不记录编译目录，也无路径规范化。**
2. **运行期怎么用**：`dbg_list_source`（`debug.c:388`）直接 `fopen(li->filename, "r")`，无 comp_dir 拼接、无搜索路径，失败即报 `cannot open source file`。
3. **cwd 不匹配**：lit cwd 为 `build/debug/test`，相对路径 `test_pkg/pkg_with/__pkg_with__.kl` 解析到不存在的位置。

断点只比对 lineinfo 的行号与文件名后缀，不需要打开文件，故不受影响。

</details>

<details>
<summary>💥 影响</summary>

- 仅调试器 `l`（列源码）；不崩溃、不显示错值，报错明确。
- **预编译外模块 + 运行 cwd ≠ 编译 cwd 必然命中**；真实用户（A 目录编译包、B 目录调试）同样踩中。
- 主模块通常不受影响：`--debug` 用传入路径现编译，cwd 一致。
- 测试侧：跨模块 `l` 的正向覆盖目前全仓库仅此一处，移除后暂无覆盖；主模块 `l` 由 `test_debug_skeleton` / `test_debug_long_line` 覆盖（均绿）。

</details>

---

### 修复方案

<details>
<summary>🛠 方案 A：调试器 KOALA_PATH 兜底解析（推荐过渡）</summary>

`dbg_list_source` 中 `fopen` 失败且路径为相对时，逐个 `KOALA_PATH` 目录拼接重试。`test/` 在 KOALA_PATH 中，`test/ + test_pkg/pkg_with/__pkg_with__.kl` 可命中。

- 改动只在 `debug.c`，best-effort；源码不在 KOALA_PATH 目录下时仍失败。
- 相当于复用模块搜索路径充当 gdb 的 `directory` 搜索机制。

</details>

<details>
<summary>🛠 方案 B：编译期存绝对路径（不推荐）</summary>

koalac 把输入路径规范化为绝对路径再存 lineinfo。.klc 自包含，但把构建机目录布局烙进产物，破坏可重定位性与 CI 缓存，且改变所有剖面的输出。gdb 世界正是为避开此问题才发明 comp_dir + substitute-path。

</details>

<details>
<summary>🛠 方案 C：.klc 增记编译目录（终态，DWARF 正统）</summary>

仿 `DW_AT_comp_dir`：.klc 记录编译 cwd，调试期对相对文件名拼接 comp_dir 再打开，可另加搜索路径 / 前缀重映射。产物保持相对路径（可重定位），最「对」，但需动 .klc 格式，工作量最大。

行业惯例排序：**C > A > B**。

</details>

<details>
<summary>📚 gdb 对照</summary>

| 能力 | gdb | koala 现状 |
|---|---|---|
| 存文件名 | `DW_AT_name`（原样） | lineinfo filename（原样）✓ |
| 存编译目录 | `DW_AT_comp_dir` | 无 ✗ |
| 调试期拼接 comp_dir | 有 | 无 ✗ |
| 源码搜索路径 | `$cdir:$cwd` + `directory` | 无 ✗ |
| 路径重映射 | `set substitute-path` | 无 ✗ |
| 无源码时断点可用 | 是 | 是 ✓ |

gdb 打开源码顺序：文件名本身 → comp_dir + 相对名 → 搜索路径逐项拼接。断点只查行号表，不依赖源码文件。

</details>

<details>
<summary>🚧 未实施 / 当前绕过</summary>

- 修复未实施，方向待讨论。
- 测试绕过（已实施）：`test_debug_cross_module.kl` 命令流移除 `l`、删除 `47 -> return Res(name)` CHECK，并注释引用本 issue；行号 CHECK `(7)main()` 同步修正为 `(6)main()`（删 RUN 行导致的偏移，与本 issue 无关）。
- 修复落地后应恢复跨模块 `l` 的正向 CHECK。

</details>
