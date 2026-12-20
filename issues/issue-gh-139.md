# gh-139. kldb 无赋值能力：`p p.y=3` 误报 no field，拟增独立 `set` 命令（字面量右值+类型校验）

← 返回 [问题索引](issues.summary.md)

- [ ] 方案确认：已选 A（独立 `set` 命令 + 字面量右值 + 类型校验，`p` 保持只读），待实现
- [ ] 类型校验机制定案：字段有 `FieldObject.type`；局部/全局无运行时声明类型元数据，来源待决
- [ ] 实现 + 测试
- [ ] 关单归档

---

### 详细描述

<details>
<summary>🔍 现象</summary>

`test2.kl`（Point 类，`x`/`y` 字段），`koala --debug` 停在 main 第 12 行：

```
(kldb) p p.x
1
(kldb) p p.y
2
(kldb) p p.y=3
no field 'y=3' on Point      ← 想赋值，却被当成字段名
(kldb) p p.y
2                            ← 值未变
(kldb) n
3
```

用户期望像 gdb 那样 `p var=value` 或 `set var` 修改变量/字段，当前无任何赋值手段。

</details>

<details>
<summary>🧬 根因</summary>

`p`（`dbg_cmd_p`，`src/runtime/debug.c`）是**只读**命令：gh-138 后支持名字与字段链取值，但无赋值分支。`p p.y=3` 里字段链解析把 `.` 之后的 `y=3` 整体当字段名，`stbl_find_obj` 查不到 → `no field 'y=3' on Point`。结果正确但提示误导（用户以为能赋值）。

命令分发（`debug.c:1189-1217`）只有 `l`/`bt`/`b`/`d`/`cl`/`p`/`frame` 等，**没有 `set` 或任何写命令**。

</details>

<details>
<summary>📐 分析：合理吗</summary>

usability 缺口。gdb（`p var=val` / `set var`）、lldb（`expr var=val`）、delve（`set`）均支持调试期改值，是排查假设的基本能力。Koala 的 `p` 只读本身自洽，但：

1. 无赋值命令，无法在断点处改字段/局部量验证分支。
2. `p p.y=3` 的报错 `no field 'y=3'` 误导——应识别 `=` 并提示「`p` 只读，请用 `set`」。

</details>

<details>
<summary>🛠 可行性</summary>

**左值解析已返回可写槽**，赋值门槛低：

- 局部 `&cf->locals[slot]`、全局 `&gm->values[index]`（`dbg_find_name`）。
- 字段 `&inst->fields[index]`（`dbg_field_value`）、self 字段回退同理。

**无 GC 写屏障负担**：`OP_SET_FIELD`（`include/runtime/vm_ops.h:623-636`）直接 `inst_obj->fields[off] = regs[rs]`，无任何 barrier——GC 是停世界 mark-sweep，回收时统一扫描对象字段（`typeobj.c` 的 `_mark` 遍历 `inst->fields`）。故调试器写字段只需 `*slot = value`，不必加屏障。

赋值流程：检测顶层 `=` → 解析左值得 `TValue*` → 解析右值字面量 → 类型校验 → `*slot = value` → 回显。

</details>

<details>
<summary>🚧 约束：类型元数据不对称</summary>

类型校验所需的「声明类型」运行时可用性不一致：

- **字段**：`FieldObject.type` 是 `int` 类型码（`object.h:327`），可校验。
- **局部**：`CodeObject` 只有 `local_names`（`LocalName`：name+slot，`object.h:364-396`），**无 local_types 类型表**。
- **全局**：`GlobalObject` 仅 name/module/index（`object.h:338-343`），**无类型字段**。

所以字段可按声明类型校验；局部/全局缺声明类型元数据，校验来源需定案（见修复方案）。

</details>

---

### 修复方案

<details>
<summary>📋 选项（已选 A）</summary>

- **A. 独立 `set <左值> = <右值>` 命令 + 字面量右值 + 类型校验**（✅ 已选）：`p` 保持纯打印，语义清晰、风险可控。
- **B. gdb 风格 `p <左值>=<右值>`**：复用 `p`，但混淆打印与赋值。
- **C. 仅改提示**：检测到 `=` 时提示「`p` 只读，请用 `set`」，不实现赋值。
- **D. 仅记录缺口**：方案后续再定。

用户拍板 **A**。

</details>

<details>
<summary>🧩 设计要点（待实现）</summary>

- **命令**：`set <lhs> = <rhs>`，分发入口加在 `p` 旁（`debug.c:1214` 附近）；`p` 不变。
- **左值**：复用 `dbg_find_name` / `dbg_field_value` / `dbg_walk_fields` 解析到可写 `TValue*`；裸名未命中局部/全局时回退 self 字段（与 `p` 一致，优先级 局部 > 全局 > self 字段）。
- **右值（先字面量）**：int / float / bool（`true`/`false`）/ `nil` / string（`"..."`）。string 需经运行时分配器构造 GC 对象，创建期间用 shadowstack  rooting 防回收。
- **类型校验**：字段按 `FieldObject.type`；局部/全局类型来源待决（候选：① 补运行时类型元数据；② 按当前值 tag 近似校验；③ 局部/全局暂不校验仅字段校验）。
- **回显与报错**：成功用 `dbg_print_value` 回显新值；错误细分 `no field 'x' on T` / `'<path>' is not an object` / 类型不匹配 / 优化掉的局部无槽不可赋值。
- **提示**：`p` 参数含顶层 `=` 时提示改用 `set`（可选）。

</details>

<details>
<summary>⚠️ 已知限制 / 待决</summary>

- 右值**完整表达式**（`p.x+1`、函数调用）暂不做，需 mini 求值器，工作量大，后续再议。
- 局部/全局**类型校验来源未定**（无运行时声明类型元数据），是实现前必须拍板的点。
- **优化掉的局部**无寄存器槽，不能赋值（字段经元数据仍可）。
- 写引用值进字段虽无屏障，但右值对象创建期间必须 rooting；赋 nil 给非可选类型应被类型校验拒绝。

</details>