# gh-144. 默认 fmt 对无自定义 fmt 的类实例展开字段：module.Name{field: value}

← 返回 [问题索引](../issues.summary.md)

- [x] 方案确认：A（改全局默认 fmt），类型名带模块前缀（用户确认）
- [x] 实现：`_default_fmt` 按声明顺序展开字段，str 加引号，`__thread` 栈防循环/限深
- [x] 更新受影响测试 CHECK（7 个文件）+ 新增 `test_default_fmt_fields.kl`
- [x] 全量回归（debug / asan / 全量库）+ kldb demo 验证
- [x] 关单归档

---

### 详细描述

<details>
<summary>🐞 现象</summary>

对没有实现 `fmt` 的类，默认打印只有地址，毫无信息量，kldb `info locals` / `p` 尤其难受：

```text
(kldb) info locals
  sum = 7
  box = <kldb-demo.Box object at 0x76f2bacda210>
```

</details>

<details>
<summary>🔍 根因</summary>

`src/runtime/native_libs.c` 的 `_default_fmt` 只写 `<%s.%s object at %p>`。而运行时元数据（`tp->fields` 按声明顺序存 `FieldObject`，`field->index` 对应 `InstObject->fields[]`）足以展开全部 Koala 可见字段，kldb 的 `dbg_field_value`（gh-138）已在用同一套元数据。

</details>

---

### 修复方案

<details>
<summary>🛠️ 已实施</summary>

方案 A（用户确认，类型名带模块前缀）：

- 有 Koala 字段的类实例输出 `module.Name{field: value, ...}`，字段按声明顺序（`tp->fields` 天然有序，无需排序）；`std/builtin` 省略模块前缀（与 `_type_fmt` 一致）。
- 字段值统一走 `kl_call_fmt`：字段类型自带 `fmt` 时用它（如 `Loud(7)`）；`str` 字段加双引号，空串/空白可见；`nil`、list、bytes 等沿用各自 fmt（bytes 自带截断）。
- 防递归：`__thread` 访问栈（fmt 可能跑在任意 M 线程），重复对象或深度超过 16 时收敛为 `module.Name{...}`。
- 无字段的类（`Plain`/`Foo`/native 类型等）保持旧格式 `<module.Name object at %p>`，身份语义不变。

受影响文件：

- `src/runtime/native_libs.c`：重写 `_default_fmt`，新增 `_fmt_type_name` 与线程局部防护栈。
- CHECK 更新：`test_new_2/3.kl`、`test_misc_1/4.kl`、`test_generic_bound.kl`、`test_linked_list_2.kl`、`test_stack.kl`。
- 新增 `test/test-run/test_default_fmt_fields.kl`：普通字段、嵌套、自定义 fmt 字段、循环引用、超深链、无字段类、str 引号、nil、list 字段。

</details>

<details>
<summary>⚠️ 已知限制</summary>

- 字段值经 `kl_call_fmt` 会执行用户自定义 fmt；若用户 fmt 自身无限递归（不经过默认 fmt），防护栈不拦截——与旧行为一致，属用户代码缺陷。
- 两个字段值相同的不同实例，默认 fmt 输出相同（旧格式靠地址区分）；相等性判断仍走 `__eq__`/hash，不受影响。
- str 字段只加引号不做转义，含引号/换行的字符串显示可能歧义；如需 repr 级转义另行讨论。

</details>

<details>
<summary>✅ 验证</summary>

- `./build-debug.sh` + `./test-debug.sh`：734/734 通过（1 unsupported 为既有项）+ C 16/16。首轮 `test_generic_bound.kl` 失败系新 CHECK 预期笔误：`Wrapper[int]()` 的 `var val T` 未初始化运行时为 `nil`（非 0），实际输出 `Pair{first: 0, second: nil}` 正确——新 fmt 恰好暴露了未初始化字段；修正 CHECK 后全过。
- `./test-asan.sh`：734/734 + C 15/15 全过（含 leak 检查）。
- kldb 重跑 `/tmp/kldb-demo.kl`（`b 15` → `c` → `frame 0`）：`info locals` 显示 `box = kldb-demo.Box{v: 7}`，`p box` 同；`info args` 不受影响。
- `./build-std-koala-examples.sh`：250 个测试套件全部 `0 failed`，wombat 5/5、3 包全过。

</details>