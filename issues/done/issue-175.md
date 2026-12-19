# 175. `b` 支持模块名限定断点：`b <module>:<func>` / `b <module>:<line>` 精确搜索

→ [返回索引](../issues.summary.md)

- [x] `b <module>:<func>`：只在指定模块内解析函数
- [x] `b <module>:<line>`：只在指定模块内按行号解析
- [x] 模块名匹配：完整路径精确优先，唯一 `/` 边界后缀次之，歧义列候选拒绝
- [x] 回归测试扩展与三套验证、文档同步

---

### 详细描述

---

<details>
<summary>🔍 需求（issue-173 后续增强）</summary>

issue-173 让 `b <func>` / `b <file>:<line>` 全局搜索（当前模块优先、
首命中生效），但同名函数/行号跨模块撞车时无法精确指定目标。用户要求：
`b` 保持全局搜索，同时支持模块名限定做精确搜索。

</details>

<details>
<summary>🧭 设计</summary>

沿用冒号限定符（与 `file:line` 一致）：

- `b <lhs>:<纯数字>`：先按 `file:line` 全局解析（既有语义不变），未命中
  再把 lhs 当模块名，在该模块 lineinfos 内按行号解析（不限文件名，
  `dbg_find_line_pc` 泛化支持 file 为 NULL）；
- `b <lhs>:<非数字>`：模块限定函数（原先此形式报 invalid）——只在指定
  模块内解析，无全局回退；rhs 再含冒号仍报 invalid；
- 模块名匹配（`dbg_find_module` + `ModQuery`，经 `kl_foreach_module`）：
  完整路径 strcmp 精确命中即停；否则收集 `/` 边界后缀匹配
  （`pkg_with` → `test_pkg/pkg_with`），唯一则用，多个则打印
  `ambiguous module name: '<m>', candidates:` + 候选路径并拒绝；
- 报错：`module not found` / `function not found: '<f>' in module '<m>'`
  / `no line <n> in module '<m>'`；file:line 回退路径静默查模块
  （quiet），保持原 `no line <n> in '<file>'` 文案。

</details>

### 修复方案

---

<details>
<summary>🛠️ 已实施</summary>

- `src/runtime/debug.c`：`dbg_find_line_pc` 支持 file NULL；新增
  `ModQuery` / `dbg_mod_query_visit` / `dbg_find_module(name, quiet)`；
  `dbg_cmd_b` 冒号分支重构为「数字 rhs → file:line 全局 + module:line
  回退」「非数字 rhs → module:func 精确」；
- `test_debug_cross_module.kl` 扩展：`b pkg_with:make` /
  `b test_pkg/pkg_with:47` / `b pkg_with:20`（去重消息证明解析到同一
  pc）+ 三种报错文案断言；
- `docs/koala_debug.md` §4.3 模块限定断点条目 + §4.5 命令表新行。

</details>

<details>
<summary>✅ 验证</summary>

- 手工（pkg_with 覆盖层）：`b pkg_with:make` → :47、
  `b test_pkg/pkg_with:47` / `b pkg_with:20` 去重命中、
  `b nosuchmod:make` / `b pkg_with:nosuch` / `b pkg_with:999` 报错正确；
- 手工歧义场景（dup_a/shared + dup_b/shared 双覆盖层）：`b shared:make`
  列候选拒绝，`b dup_a/shared:make` 精确命中；
- debug lit 718/718 + C 16/16；release lit 718/718 + C 16/16；
  asan lit 718/718 + C 15/15，无 ASan/LSan 报错。

</details>
