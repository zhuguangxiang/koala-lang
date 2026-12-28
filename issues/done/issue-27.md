# 27. 参数/实参列表右括号前换行会被 ASI 插入分号而报错

→ [返回索引](../issues.summary.md)

- [x] 已修（2026-12-28）—— 形参列表：`param_list` 容忍尾随 `;`（含位置参数 + 关键字参数混合）
- [x] 已修（2026-12-28）—— 调用实参列表：`call_expr` 新增 `primary_expr '(' call_arg_list semi ')'`
- [x] 已修（2026-12-28）—— 下标 `[]` 与元组 `()` 的同类不一致：`index_expr`、`tuple_expr` 各补产生式
- [x] 已补测试（2026-12-28）—— `test/test-run/test_delim_newline_semi.kl`（正向 17 项）+ `test/test-kl/test_grouped_paren_newline.kl`（负向守卫）
- [x] 设计裁定（2026-12-28）—— **尾逗号不允许**：调用实参/形参/下标表的最后一个元素后不得带逗号，`f(1,)`、`func f(a int,)`、`a[0,]` 均为语法错误；list/map 字面量的既有容忍（`[1, 2,]`、`{1: 2,}`）与单元素元组 `(1,)` 的必需逗号不变。曾按方案 A 实现 7 条产生式（零冲突）后按用户裁定整体回滚，koala.y 与 HEAD 零差异；已入手册 Functions 节；`openai_demo.kl` 应去掉尾逗号改写（`koala/openai` 模块缺失为独立问题）

---

### 详细描述

<details>
<summary><b>🔍 现象</b></summary>

多行写函数签名时，若最后一个形参单独占一行、`)` 另起一行，报 `expected a valid function declaration.`：

```
func f(
    a int, b bool
) {}
```

把 `)` 提到最后一个形参同行（`a int, b bool) {}`）即通过；**`(` 之后换行是允许的**。

</details>

<details>
<summary><b>🔍 现象（调用实参列表）</b></summary>

同一规则在**调用实参列表**上同样触发，且不限于类型关键字——末实参是普通字面量即可：

```
func main() {
    print(1
    )
}
```

报 `expected an expr list or ')'`，随后连带 `expected '}'`。把 `)` 提到 `1` 同行即通过。

**关键不一致**：列表/字典字面量的闭合括号独占行是**允许**的，唯独调用的 `)` 不行：

| 写法 | 修复前 | 修复后 |
| --- | --- | --- |
| `print(1` 换行 `)` | ❌ | ✅ |
| `print(1,` 换行 `)` | ❌ | ❌（尾逗号，设计不允许） |
| `let x = [1,` 换行 `2` 换行 `]` | ✅ | ✅ |
| `let d = {"a": 1,` 换行 `"b": 2` 换行 `}` | ✅ | ✅ |
| `f("x",` 换行 `[1, 2])` | ✅（`)` 紧跟末实参） | ✅ |

</details>

<details>
<summary><b>📝 记录更正（2026-12-28 复测）</b></summary>

原记录两处说法过宽，已按实测改正：

1. **「`(` 之后换行、实参之间换行都允许，只有末实参与 `)` 之间的换行致命」——不准确。** 实参之间的换行只要**前一个实参以 ASI 触发符结尾**（字面量、ID、`)`、`}` …）就会插 `;`，一样报错：

   ```
   print(add(1, 2)
       , 3)          // error: expected an expr list or ')'
   ```

   修复后这种写法**依旧报错**（本次只容忍闭合符前的尾随 `;`，见「未实施」）。

2. **「`[]`/`{}` 字面量容忍」——只对字面量成立。** 下标 `m[1][` 换行 `0` 换行 `]`、元组 `(1,` 换行 `2` 换行 `)` 此前同样报错，本次一并处理。

</details>

<details>
<summary><b>🧠 根因</b></summary>

`bool`/`int`/`str` 等**类型关键字都在 `koala.l` 的 `semicolon()` 结束符集合里**（`src/parser/koala.l:22-28`，另含 `INT_LITERAL`、`STRING_LITERAL`、`ID`、`SELF`、`)`、`]`、`}` 等），闭合符前的换行触发 ASI，插入的 `;` 落在元素表与 `)` 之间，文法不接受。

差异只在文法容忍度，与词法无关：`list_expr` 早就有 `'[' expr_list semi ']'`（`koala.y:4044`）、`map_expr` 有 `'{' map_list semi '}'`（`:4099`）、lambda 体有 `... ';' '}'`——**`param_list` / `call_expr` / `index_expr` / `tuple_expr` 只是漏了对应产生式**。

</details>

<details>
<summary><b>💥 影响</b></summary>

**不是缺陷而是 ASI 的既有规则**，但写多行签名时很容易踩到，且报错位置指向 `(` 而不是换行处，**不易定位**。

**实际阻塞**：`koala-libs/examples/rest/openai_demo.kl` 用了「每个实参独占一行、`)` 也独占一行」的主流排版。该示例每个调用都带尾逗号（`8,` 换行 `)`），按设计裁定应去掉尾逗号改写；`koala/openai` 模块缺失为独立阻塞。

</details>

---

### 修复方案

<details>
<summary><b>🛠 已实施</b></summary>

沿用仓库里 `list_expr` / `map_expr` / lambda 体的既有做法，给缺口的四个元素表各加「闭合符前容忍一个 `;`」的产生式，共 6 条（`src/parser/koala.y`）：

| 位置 | 产生式 |
| --- | --- |
| `:1900` | `param_list: id_type_arg_list semi` |
| `:1904` | `param_list: kw_arg_list semi` |
| `:1908` | `param_list: id_type_arg_list ',' kw_arg_list semi` |
| `:3720` | `primary_expr '(' call_arg_list semi ')'` |
| `:3815` | `primary_expr '[' index_expr_list semi ']'` |
| `:4186` | `'(' expr_list ',' expr semi ')'` |

两点刻意收敛：

- **只容忍 `semi`，不容忍 `,`。** 试过把分隔符抽成 `close_sep: ',' | semi` 让尾逗号也一并支持，`bison -dvt` 报 **5 个 shift/reduce 冲突**（状态 376/445/446/530/753）——`,` 既当元素分隔符又当尾随分隔符，在 `call_kw_arg_list` 之后无法用 LALR(1) 判定。`;` 从不当元素分隔符，所以无冲突。
- **元组只接受 `'( expr_list ',' expr semi ')'`**，即必须有真逗号。若写成 `'(' expr_list semi ')'`，`(1 + 2` 换行 `)` 会被静默当成单元素元组，把括号分组悄悄改变语义——故保持报错，并加了负向测试钉住。

</details>

<details>
<summary><b>✅ 验证</b></summary>

- `bison -dvt --output=/tmp/x.c --defines=/tmp/x.h src/parser/koala.y`：**0 shift/reduce、0 reduce/reduce 冲突**（仓库标准是零冲突）。
- `lit build/{debug,release,asan}/test`：**737 通过 / 0 失败 / 4 不支持**（4 项为既有 `not implemented` 标记，与本条无关）；C 单测 ctest 全过。
- `test/test-run/test_delim_newline_semi.kl`：正向 17 项覆盖「`)` 独占行」的调用、形参（普通 / 泛型 / 带默认值）、关键字实参、嵌套双层换行调用、方法调用、下标与切片、元组，以及原本就正常的对照组；两条 RUN 行分别跑传统与 `-O` 流水线，17 行输出完全一致。
- `test/test-kl/test_grouped_paren_newline.kl`：负向守卫——`(1 + 2` 换行 `)` 必须仍报 `expected ')'`，`print(int("1")` 换行 `int("2"))` 必须仍报 `expected an expr list or ')'`，且恰好只有这两条错误。

</details>

<details>
<summary><b>🚧 未实施与设计裁定</b></summary>

- **尾逗号（设计裁定：不允许，2026-12-28 结案）**：`f(1,)`、`x[1,]`、`func f(a int,)` 保持语法错误。当日曾按方案 A 给 `call_expr` / `index_expr` / `param_list` 补 7 条尾逗号产生式——尾逗号直接挂元素表（`expr_list` / `call_kw_arg_list` / `index_expr_list` / `id_type_arg_list` / `kw_arg_list`）而非包装符 `call_arg_list` / `param_list`，避开 LALR(1) 的 shift/reduce 冲突，bison 零冲突，正/负向探针与 lit 全过，`f(1,,)` / `f(a=1,,)` 仍拒绝；用户裁定**不需要支持**，整体回滚（koala.y 与 HEAD 零差异），新增测试一并删除。设计边界：调用实参/形参/下标表不容忍尾逗号；list/map 字面量保留既有容忍（`[1, 2,]`、`{1: 2,}`），单元素元组 `(1,)` 的逗号是语法必需；已写入手册 Functions 节。`func f(a int,)` 的 NULL 路径崩溃仍由 [gh-178](issue-gh-178.md) 守卫覆盖（干净报错）。
- **实参之间以 ASI 触发符结尾后的换行**（`print(add(1, 2)` 换行 `, 3)`）：仍报错。要支持得让 `;` 充当实参分隔符，与 ASI 语义正面冲突，不在本条范围。
- 报错位置仍未指向换行处：容忍之后不再是问题。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-22 记录于 kparse 编写期间，已按「`)` 与最后一个形参同行」的写法规避。

2026-11-24 补充调用实参列表场景：改 `koala-libs/examples/rest/openai_demo.kl` 头部注释时做 `koala -c` 校验，发现该示例本就编译失败，收窄后确认与本条同源，故并入本条而非新开编号。

2026-12-28 实施文法容忍（6 条产生式 + 2 个测试文件），复测时发现尾逗号场景独立于 ASI，拆为剩余项。

2026-12-28 用户裁定尾逗号**设计不允许**：方案 A 的 7 条产生式整体回滚（koala.y 与 HEAD 零差异），剩余项以设计裁定关闭，本条全部结案归档；设计说明写入手册 Functions 节，GitHub #25 同步关单。

</details>
