# gh-138. kldb `p` 仅名字查找：`self.x`/`p.x` 字段表达式与裸字段名不可打印，报错误导 optimized away

← 返回 [问题索引](../issues.summary.md)

- [x] 根因定位：`dbg_cmd_p` 纯名字查找（寄存器 → 局部名字表 → globals），无表达式解析
- [x] 方案确认：A 字段链 / B 裸名 self 回退 / C 报错细化（一并做）
- [x] 实现 + 测试
- [x] 关单归档

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`test2.kl`（Point 类，`__init__` 内 `x = _x`），`koala --debug` 停在第 5 行：

```
(kldb) p self
<test2.Point object at 0x7aeb4a4500d0>      ← 可打印
(kldb) p x
no local or global named 'x' (optimized away?)
(kldb) p self.x
no local or global named 'self.x' (optimized away?)
(kldb) p p.x        （main 帧）
no local or global named 'p.x' (optimized away?)
```

</details>

<details>
<summary>🧬 根因</summary>

`dbg_cmd_p`（`src/runtime/debug.c:896-948`）是**纯名字查找**，无表达式解析：

1. `r<i>` → 原始寄存器槽；
2. 整串 arg 匹配 `co->local_names`（调试名字表）；
3. 整串 arg 匹配模块 globals；
4. 都不中 → `no local or global named '%s' (optimized away?)`。

`x` 是 `self` 的**字段**，不是局部量/全局量；`self.x` / `p.x` 是**表达式**，被当成一个标识符整体查找，必然落空。

</details>

<details>
<summary>📐 分析：合理吗</summary>

**与现有设计自洽，但 usability 不合理**，两个层次的缺口：

1. **字段访问表达式不支持**（`p self.x` / `p p.x`）：pdb / delve / gdb / lldb 均支持 `p obj.field`，这是调试器基本能力。且 `(optimized away?)` 提示**误导**——`self.x` 从来不是变量，谈不上被优化掉。
2. **裸字段名与语言语义脱节**（`p x`）：Koala 方法体内裸 `x` 的语义就是 `self.x`（隐式 self 访问，`x = _x` 编译为对 self 的 set_field）。调试器的作用域解析应与语言一致：帧内有 `self` 时，裸名未命中局部/全局应回退到 self 的字段。Python pdb 里 `p x` 失败是因为 Python 语言本身没有隐式字段访问，Koala 不同。

`p self` 能打印是因为 `self` 是 `__init__` 的命名局部量（参数槽），命中名字表——这部分正常。

</details>

<details>
<summary>🛠 可行性</summary>

运行时类对象保留字段元数据：`TypeObject.fields`（`object.h:282`）存 FieldObject，含 `name` 与 `index`（`object.h:328`，实例 `fields[]` 下标）；实例按 `fields[index]` 取值。**按名解析字段不依赖调试信息，优化后仍可用**，与现有「名字表缺失才报 optimized away」的保守原则不冲突。

</details>

---

### 修复方案

<details>
<summary>📋 选项（待讨论）</summary>

- **A. `p` 支持 `name(.field)+` 链**：基名走现有查找（局部/全局/寄存器），逐级按对象类型的字段表 name → index → `fields[index]`；某级不是对象或无该字段时报 `no field 'x' on Point`，不再说 optimized away。
- **B. 裸名 self 回退**：局部/全局未命中、当前帧有 `self` 且其类型有该字段 → 打印字段值（可显示为 `self.x = 1` 注明来源），匹配语言隐式 self 语义。
- **C. 报错细化**：参数含 `.` 时按表达式路径报错，区别于「名字被优化」。

建议 A + B + C 一并做；实现集中在 `dbg_cmd_p`，复用 `dbg_print_value` 打印。

</details>

<details>
<summary>✅ 实现（2026-12-20）</summary>

`src/runtime/debug.c` 把 `dbg_cmd_p` 拆为三个静态 helper + 重写的命令入口：

- `dbg_find_name(cf, name)`：基名解析（`r<i>` 寄存器 → 局部名字表 → 模块 globals），返回 `TValue*`，未命中返回 NULL。
- `dbg_field_value(val, name)`：单字段读取。`is_ref`/`is_intf` → `to_obj` → `OB_TYPE` 取类型，限 `TP_FLAGS_CLASS`；`stbl_find_obj(&tp->members, name)` 静默查成员，`IS_TYPE(m, &field_type)` 判字段，按 `FieldObject.index` 取 `InstObject.fields[index]`（带下标越界保护）。用运行时元数据，opt 后仍可用。
- `dbg_walk_fields(val, base, chain)`：逐级走 `.f1.f2...`，首个失败步报错——非对象报 `'<path>' is not an object`，缺字段报 `no field '<name>' on <Type>`（C）。
- `dbg_cmd_p`：含 `.` 走字段链（A）；裸名命中局部/全局直接打印；未命中且帧内有 `self` 则回退 `self.<name>`，显示 `self.x = ...`（B），优先级 局部 > 全局 > self 字段；纯名字缺失才报 `(optimized away?)`，`r<i>` 越界保留原诊断。

测试 `test/test-run/test_debug_field.kl`（INIT/MAIN/SHADOW 三组）：裸名 self 回退、`self.x`/`p.x`/两级链 `p.inner.x`、缺字段 `Point`/`Inner`、非对象基名、局部遮蔽 self 字段。文档 `docs/koala_debug.md` §4.5 命令表 + §5.6 语义。

回归：debug/release/asan lit 各 723/723，C 16/16/15，全过。

</details>
