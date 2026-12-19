# 176. 方法断点自然写法：`b Res.use` / `b use`（点号翻译 + 裸名 `$` 后缀匹配）

→ [返回索引](../issues.summary.md)

- [x] 点号写法 `b Res.use` / `b pkg_with:Res.use`（翻译为 mangled 名精确匹配）
- [x] 裸方法名 `b use` / `b pkg_with:use`（mangled 名最后一个 `$` 后的后缀匹配）
- [x] 精确函数名优先于方法后缀；全局/模块限定两条路径一致
- [x] 回归测试扩展与三套验证、文档同步

---

### 详细描述

---

<details>
<summary>🔍 需求（issue-175 后续）</summary>

方法的 CodeObject 名是 mangled 名（`Res$use`、`Res$__init__`），此前
`b use` / `b pkg_with:use` 报 function not found，只有 `b Res$use` 能
命中——要求用户知晓内部 mangling 规则，不自然。用户要求方法也能方便
地下断点。

</details>

<details>
<summary>🧭 设计</summary>

在 `dbg_resolve_bp` 的函数名解析内做两层扩展（全局与模块限定共用同
一解析器，行为自动一致）：

1. 点号翻译：查询名含 `.` 时复制为 `Class$method`（`.` → `$`）做精确
   匹配；超长（>= 256）拒绝；
2. 裸名后缀回退：查询名不含 `$` 时，第二遍扫描按 mangled 名最后一个
   `$` 之后的部分匹配（`strrchr`）；
3. 优先级：精确函数名（第一遍）永远先于方法后缀（第二遍）；同名方法
   跨类/跨模块时沿用全局首命中语义；模块限定形式仍只搜指定模块。

</details>

### 修复方案

---

<details>
<summary>🛠️ 已实施</summary>

- `src/runtime/debug.c` `dbg_resolve_bp`：点号翻译 + 裸名 `$` 后缀第二
  遍扫描，函数头注释同步；
- `test_debug_cross_module.kl`：新增 `b Res.use` / `b pkg_with:Res.use`
  / `b use` / `b pkg_with:use` 四条命令，去重消息断言证明四种写法与
  `b Res$use` 解析到同一 pc；
- `docs/koala_debug.md` §4.3 方法断点条目改写（三种写法等价 + 优先级）。

</details>

<details>
<summary>✅ 验证</summary>

- 手工（pkg_with 覆盖层）：`b Res.use` / `b pkg_with:Res.use` / `b use`
  / `b pkg_with:use` / `b Res$use` 全部解析到 `Res$use:20`，去重消息
  正确；`b nosuchmethod` 报错文案不变；
- 手工优先级用例（同名函数 foo + 方法 C$foo）：`b foo` 命中函数 foo
  而非方法；
- debug lit 718/718 + C 16/16；release lit 718/718 + C 16/16；
  asan lit 718/718 + C 15/15，无 ASan/LSan 报错。

</details>
