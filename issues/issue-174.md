# 174. 字段赋值语句无行号信息：`__init__` 体内 `b <line>` 失败、`s` 步入显示调用方行号

→ [返回索引](issues.summary.md)

- [ ] 字段赋值语句（如 `name = _name`）补行号信息
- [ ] `s` 步入无行号函数体时的停下点显示修正（不应借用调用方行号）
- [ ] 回归测试与三套验证

### 详细描述

---

<details>
<summary>🔍 现象（issue-173 修复验证中发现）</summary>

`test/test_pkg/pkg_with/__pkg_with__.kl`（`--simple-ra` 编译）：

- `Res.__init__` 体 `name = _name`（第 8 行）：`b __pkg_with__.kl:8` →
  `no line 8`；第 9 行（`}`，隐式返回）同样 `no line 9`；
- `Counter.__init__` 体 `count = 0`（第 29 行）：`b __pkg_with__.kl:29` →
  `no line 29`；
- 从 `make:47`（`return Res(name)`）`s` 步入 `Res$__init__`，停下点显示
  `__pkg_with__.kl(47)Res$__init__()`——行号与源码行都是**调用方**的；
  `bt` 的 #0 帧同样显示 (47)。`p _name` 正常（名表完整）。

即整个 `__init__` 体没有任何 lineinfo 条目。

</details>

<details>
<summary>🧭 根因初步分析</summary>

字段赋值语句（OP_SET_FIELD 族）在 irgen/isel 路径丢失语句 loc，与
issue-172（`let x = <global>` 纯全局加载）同族但不同路径；issue-167 的
RET loc 修复在此无效，因为语句 loc 本身缺失。停下点显示借用调用方行号
是 `find_lineinfo` 未命中时的回退行为，待行号补齐后自然消失，但回退
语义本身也值得审视（显示 `?` 还是调用方行）。

</details>

<details>
<summary>📋 最小复现</summary>

```sh
mkdir -p /tmp/xdbg/test_pkg
koalac test/test_pkg/pkg_with/__pkg_with__.kl --cgen --write-klc --simple-ra \
    --package-name=test_pkg/pkg_with -o /tmp/xdbg/test_pkg/pkg_with.klc
printf 'pub class Res {\n    name str\n    pub __init__(_name str) {\n        name = _name\n    }\n}\nfunc main() {\n    let r = Res("x")\n    print(r.name)\n}\n' > /tmp/xdbg/field.kl
printf 'b field.kl:5\nc\n' | koala --debug /tmp/xdbg/field.kl
# no line 5 in 'field.kl'（字段赋值行断不上）
```

</details>

### 修复方案

---

<details>
<summary>🛠️ 建议修复策略（待讨论）</summary>

1. 排查 irgen/isel 字段赋值（set_field）路径的语句 loc 传递，参照
   issue-167 的 `emit_loc(insn, stmt->loc)` 做法；与 issue-172 一并排查
   「哪些语句类别整体缺 loc」；
2. 审视 `find_lineinfo` 未命中时的停下点显示回退语义；
3. 回归：`b <字段赋值行>` 可断、`s` 步入 `__init__` 显示自身行号；
   debug/release/asan 三套全量。

</details>
