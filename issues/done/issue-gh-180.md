# gh-180. 语法错误恢复: index/map 空指针崩溃与 klass_list 恢复死循环

→ [返回索引](../issues.summary.md)

- [x] 修复 `parse_index` 循环后 NULL `arg` 解引用 —— **已修复（2026-12-28）**：跳过循环后补 `if (!arg) return;`。复测 `func main() { let l = [1]; let a = [1]; let x = a[l.0] }` 报 `expected an identifer.`（255，修复前 SEGV 于 parser_expr.c:3926 `arg->kind`）
- [x] 修复 `parse_map_entry` NULL 键/值解引用 —— **已修复（2026-12-28）**：前置 `if (!key || !val) return;`，条目保持无类型由 `parse_map` 的 `if (!e->ts)` 跳过。复测 `{l.0: 2}` / `{1: l.0}` 均报 `expected an identifer.`（255，修复前 SEGV 于 :875 `key->ctx` / :880 `val->ctx`）
- [x] 修复 `klass_list error` 恢复死循环 —— **已修复（2026-12-28）**：移除该产生式的 `yy_clear_ok`，留在恢复态让 bison 丢弃 token 或 EOF 中止。复测 10 个挂起探针（`class C : Bad. {}`、`class C : Other }`、`class C : Other &`、trait 变体等）全部有界诊断（255，修复前无限刷屏 `Too many errors` 直至超时/磁盘写满）
- [x] B 类其余站点实证分析 —— **已完成，无需修改**：类型列表 push（map_type/set_type/optional_type_list/base_type_list）下游 `resolve_type` 已有 `if (!_ts) return NULL` / `if (!ts) continue` / `if (!arg) continue`；`map_list` NULL 条目有 `if (!e) continue`；`klass_list` NULL push 有 `parse_bases` 的 `if (!ts) continue`；`type_param_list` NULL 探针干净；dot NULL lhs 有 `parse_dot_inner` 守卫、slice NULL 分量有 `parse_slice` 守卫；annot_param/atom_primitive_type 无错误产生式不可能产出 NULL。38 个探针修复后全部 rc=255 有界诊断
- [x] 补回归测试并三套全量回归 —— **已完成**：新增 `test/test-kl/test_syntax_null_guard2.kl`（INDEX/MAP/KLASS 前缀，缓冲函数吸收 class 恢复吞 token）；三套回归结果见下方测试块

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

三个语法错误输入使 `koalac` 崩溃或挂起（debug 构建实证）：

```koala
func main() { let l = [1]; let a = [1]; let x = a[l.0] }   // SEGV (139)
func main() { let l = [1]; let m = {l.0: 2} }              // SEGV (139)
func main() { let l = [1]; let m = {1: l.0} }              // SEGV (139)
class C : Bad. {}                                          // 挂起，无限刷屏
class C : Other }                                          // 挂起（无 NULL 也触发）
```

挂起变体共 10 个：`Bad. {}` / `Bad.` EOF / `Bad. ;` / `Bad.` 换行 `{}` / `Other & {}` / `Other & Bad. {}` / `Other }` / `Other &` EOF / 后随 `func main()` / trait 同路径。刷屏速度约 1GB/s，曾写满 12GB 磁盘配额。

</details>

<details>
<summary><b>🧭 根因（gdb 实证）</b></summary>

1. **parse_index**（parser_expr.c:3926）：下标向量遍历已有 `if (!arg) continue`，但循环结束后无条件使用 `arg->kind` 区分 slice/普通下标；唯一元素为 NULL（`l.0` 经 `primary_expr '.' error` 归约为 NULL 后压入 `index_expr_list`）时循环跳过、`arg` 保持 NULL → 解引用崩溃。
2. **parse_map_entry**（:875/:880）：`map: expr ':' expr` 的键或值经错误恢复为 NULL 时，`expr_from_map_entry` 原样包装，语义遍历直接 `key->ctx` / `val->ctx` 解引用。
3. **klass_list error 死循环**（koala.y）：`yy_clear_ok` = `if (need_clear(token)) yyclearin; yyerrok`。前序恢复（如 `klass_type: ID '.' error`）吞掉 `{` 后，lookahead 变成 `}` 或被 `need_clear` 保留的语句关键字（FUNC 等），无法跟随 `extends` → 报错弹栈回到 `klass_list` 状态 → 再次归约 `klass_list error` → `yyerrok` 重置错误态 → 同一 token 再次报错 → 无限循环；EOF 处同样循环（EOF 不可丢弃）。v9 探针（`class C : Other }`，全程无 NULL）证明死循环是纯语法恢复 bug，与 NULL 传播无关。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [gh-179](issue-gh-179.md)：同族 NULL 传播加固（call/index/tuple/NOT），本 issue 是其「B 类潜在组」的实证续篇。
- [gh-178](issue-gh-178.md)、[gh-140](issue-gh-140.md)：同批语法错误恢复崩溃系列。
- GitHub: zhuguangxiang/koala-lang#180。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法</b></summary>

- `parse_index`：遍历循环后补 `if (!arg) return;`（错误已报，停止分析），与同函数 `if (!lhs) return` 风格一致；
- `parse_map_entry`：key/val 声明提前，前置 `if (!key || !val) return;`，条目无类型由 `parse_map` 既有 `if (!e->ts)` 分支跳过；
- `koala.y klass_list error`：移除 `yy_clear_ok`，保留在恢复态（yyerrstatus=3），bison 正常丢弃无法移进的 token 或在 EOF 中止；注释说明循环机理。语法不变，bison 零冲突。

</details>

<details>
<summary><b>🧪 测试</b></summary>

`test/test-kl/test_syntax_null_guard2.kl`：INDEX 前缀锁定 `a[l.0]` 诊断；MAP 前缀 3 条连续 CHECK（idx/key/val 任一崩溃都会使后续诊断静默）；KLASS 前缀锁定 C1/C2 的 `expected and identifier.` + `expected '&' and type.`，C3（`class C3 : Other }`）作纯语法死循环绊线——死循环回归时 lit 120s 超时判失败。class 错误恢复会吞 token 直到下一个 `{`，测试以 buffer1/buffer2/main 缓冲函数捐献函数体吸收。三套全量回归：debug/release/asan lit 各 739 过 / 4 unsupported / 0 失败，ctest 18/18/17。

</details>
