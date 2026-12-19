# 159. OSR 入口参数守卫对自由函数不生效：`cs.nargs` 未赋值恒为 0

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复：加载时从 ITEM_FUNC 元数据为自由函数补赋 `cs.nargs`（方案 1），OSR 守卫对自由函数（含被提升的 lambda）生效

> 来源：OSR 实现评审（2026-12-17）。`load_module.c` 曾补过自由函数赋值循环，评审时按要求撤回；2026-12-19 用户确认采用方案 1，重新实现。

---

### 详细描述

<details>
<summary><b>🐞 现象</b></summary>

`eval.c` 的 `jit_try_osr` 在查桩前做参数守卫：

```c
int nparams = co->cs.nargs;
if (co->flags & CODE_FLAG_METH) nparams++;   /* 方法的隐式 self */
if (nparams > cf->nlocals) nparams = cf->nlocals;
if (!jit_params_ok(cf->locals, nparams)) return NULL;
```

`cs.nargs` 全仓只有 `load_module.c` 的 class 循环给**方法**赋值
（`co->cs.nargs = vector_size(&meth->args) - 1`），自由函数从未赋值，恒为 0。于是自由函数
的 `nparams = 0`，`jit_params_ok(cf->locals, 0)` 循环不跑、恒返回 1，守卫等同不存在；
普通调用入口走 `kl_call_code` 时用的是实际传入的 `nargs`，两边不一致。

</details>

<details>
<summary><b>🔍 根因初步分析</b></summary>

`cs.nargs` 的语义是"声明参数个数，不含方法隐式 self"（`include/common/codespec.h`），
但只有方法一侧的加载代码填了它。OSR 发生在一个已经在解释器里跑了一半的帧上，调用时的
`args/nargs` 已不可得，只能依赖编译期可得的声明参数个数。

</details>

<details>
<summary><b>📌 影响范围</b></summary>

只影响 OSR 入口守卫：自由函数参数槽若挂着 error/no-value 这类异常 tag，解释器路径会在用到
时报错，而 OSR 直接进入原生代码（`rc_emit_osr_load` 只搬 payload 不看 tag）。字节码是静态
类型的，触发条件很窄，属于安全网缺失；不影响方法（`cs.nargs` 已赋值，再 +1 self）。

</details>

<details>
<summary><b>🧪 最小复现示例</b></summary>

自由函数带一个参数并在循环回边处 OSR（`KOALA_JIT_THRESHOLD` 调到小值），实参由求值失败的
表达式产生 error tag，即因 `jit_params_ok` 不拒绝而进入原生代码。静态类型下该场景不可从
纯 koala 源码构造（见「建议新增的测试用例」小节）。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修复策略</b></summary>

采用方案 1（用户 2026-12-19 确认）：

- `load_module.c` 在 ITEM_CODE 循环之后新增 ITEM_FUNC 元数据循环：
  `co->cs.nargs = vector_size(&meta_fn->args) - 1`（args slot 0 是空占位，与方法同约定）。
- 覆盖面：`write_meta` 对所有自由函数（含私有）写元数据；lambda 在 irgen 阶段被提升进
  模块符号表（`irgen.c:364`），泛型特化 likewise（`parser_generic.c:1204`），ITEM_FUNC 无死角。
- 跳过条件：槽位不是 CODE（`@native` / `@intrinsic` 绑定 CFunc）；`co->owner != m`
  （test 模式下 @mock stub 占据本地槽时，stub 保留自己模块的声明参数，不被覆盖）。
- 顺带清理 `CodeSpec` 死字段：删除全仓零读零写的 `filename`、`line_table`
  （addr2line 职责由 `ModuleObject.lineinfos` 承担，`.klc` 格式不受影响）。
- `jit/DESIGN.md` §17 的 ⚠️ 说明同步更新为已修复状态。

</details>

<details>
<summary><b>💡 建议新增的测试用例</b></summary>

「参数 tag 非法、断言不进入原生代码」的直接 lit 用例不可构造：字节码静态类型，error tag
在实参求值阶段即传播，不会带病进入调用。修复路径由既有用例覆盖：`test_jit_osr.kl` 的
带参自由函数（isum/bottom 等）在 TRACE/STATS 前缀下断言 OSR 实际进入——若补赋的 nargs
有误导致守卫误拒，用例会失败。全量回归（Debug/Release/ASAN）通过。

</details>
