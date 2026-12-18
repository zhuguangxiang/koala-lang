# 159. OSR 入口参数守卫对自由函数不生效：`cs.nargs` 未赋值恒为 0

← 返回 [问题列表](issues.summary.md)

- [ ] 待讨论：是否为自由函数补上声明参数个数，或改为别的实现方式

> 来源：OSR 实现评审（2026-12-17）。`load_module.c` 曾补过自由函数赋值循环，评审时按要求撤回。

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
表达式产生 error tag，即因 `jit_params_ok` 不拒绝而进入原生代码。具体用例待写。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修复策略</b></summary>

候选（待讨论）：

1. 在 `load_module.c` 加载时为自由函数（`ITEM_FUNC` 中非 `KLC_FLAGS_METH`）补
   `cs.nargs = vector_size(&_fn->args) - 1`（曾实现，评审时按要求撤回）。
2. 在 `jit_try_osr` 改用其它已有数据推断声明参数个数（目前 `CodeObject` 无对应字段）。
3. 明确判定为"仅安全网、不补"，在 `DESIGN.md` 现有 ⚠️ 说明外不再处理。

</details>

<details>
<summary><b>💡 建议新增的测试用例</b></summary>

若采用方案 1，加一个自由函数回边 OSR、参数 tag 非法的用例，断言不进入原生代码。

</details>
