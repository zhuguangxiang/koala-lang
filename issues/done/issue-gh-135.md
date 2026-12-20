# gh-135. 调试器停下点/bt 显示改 Delve 风格：func() file:line + $ 名字还原

← [返回问题索引](../issues.summary.md)

- [x] 停下点 / `bt` 显示改 Delve 风格 `> func() file:line`，mangled `$` 还原为 `.`
- [x] 断点回执 / `b` 列表 / 寄存器报错的函数名同步还原
- [x] 文档与 lit 用例同步，三套回归（debug/release/asan 均 722/722，C 16/16/15，2026-12-20）

---

### 详细描述

---

<details>
<summary>🔍 现象</summary>

停下点显示 `/tmp/ctor_bp.kl(5)Point$__init__()`：照搬 Python pdb 的
`file(line)func` 顺序，且函数名是 mangled 形式（`Class$method`），
可读性差、与 koala 编译器报错及 `b` 命令回执的 `file:line` 约定不一致，
终端/编辑器也无法按 `file:line` 点击跳转。

</details>

<details>
<summary>🧭 各调试器惯例对比</summary>

| 调试器 | 停下点显示 |
|---|---|
| Python pdb | `> /path/file.py(5)func()` ← koala 现状 |
| Go Delve | `> main.foo() /path/main.go:15` |
| GDB | `#0  foo (x=1) at file.c:5` |
| LLDB | `frame #0: 0x… prog`foo at file.c:5` |
| Node inspect | `break in file.js:5` |

</details>

---

### 修复方案

---

<details>
<summary>🛠️ 实施方案（2026-12-20，用户选定 A：Delve 风格）</summary>

1. `src/runtime/debug.c` 新增 `dbg_func_display` helper：mangled 名
   `Class$method` 显示为自然写法 `Class.method`（与 issue-176 的
   `b Class.method` 输入形式对称；`$`/`.` 均单字节，等长拷贝，超长截断）；
2. 停下点 `dbg_print_location`：`> %s() %s:%d`（函数名前置，
   `file:line` 与编译器报错一致）；无 lineinfo 时 `> func()`；
3. `bt`（`dbg_backtrace`）：`#N func() file:line`；
4. 断点登记/去重回执（`dbg_add_bp`）、`b` 列表、`p r<i>` 越界报错
   的函数名同步还原（`file:line` 部分本就一致，不动）；
5. `docs/koala_debug.md` 的「pdb 风格」表述与示例同步；
6. 受影响 lit（约 11 个文件、21 处 `.kl(N)` + 15 处 `$name` CHECK）
   按新格式定稿；debug/release/asan 三套全量。

</details>

<details>
<summary>🧾 实施记录（2026-12-20）</summary>

代码改动（`src/runtime/debug.c`）：

- 新增 `dbg_func_display` helper（`$`→`.` 等长拷贝，512 字节栈缓冲，
  超长截断）；
- `dbg_print_location`：`> %s() %s:%d`（Delve 风格，函数名前置）；
  无 lineinfo 时 `> func()`；
- `dbg_backtrace`：`#N func() file:line`；
- `dbg_add_bp` 登记/去重回执、`b` 列表、`p r<i>` 越界报错的函数名
  同步还原（`file:line` 部分本就一致，未动）；
- 断点编号不复用、空行重复上一步等 pdb 命令语义不变。

lit 同步（12 个文件、约 60 行）：`> {{.*}}file(N)func()` →
`> func() {{.*}}file:N`，`#K` 帧同理；`Point$__init__`/`Res$use` 的
显示期望改自然写法（RUN 行输入不变，`b` 两种写法均接受）；
`test_debug_cross_module.kl` 注释同步。

文档：`docs/koala_debug.md` 开头表述改为「pdb 风格命令，Delve 风格
停下点显示」。

手动验证（`/tmp/ctor_bp.kl`）：

```
breakpoint 1 at /tmp/ctor_bp.kl:5 in Point.__init__()
> Point.__init__() /tmp/ctor_bp.kl:5
    x = _x
  #0 Point.__init__() /tmp/ctor_bp.kl:5
  #1 main() /tmp/ctor_bp.kl:11
no register r99 in Point.__init__() (5 slots)
```

回归：debug/release/asan 三套全量 lit 均 **722/722**，C 测试
16/16/15，编译零警告（日志 `/tmp/test-{debug,release,asan}-135.log`）。

</details>