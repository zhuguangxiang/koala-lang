# Koala 逃逸判定与 SROA 适用规则

精确记录逃逸分析（`src/parser/opt/escape.c`）的判定规则与标量替换（`src/parser/opt/sroa.c`）的适用条件，厘清「判 NONE」与「可 SROA」是两件事。对应 [gh-157](../issues/issue-gh-157.md)。性能实测见 [koala_escape_perf.md](koala_escape_perf.md)。

> 核心结论：**NONE ≠ 可 SROA**。对象整体作为实参传入调用（除 class 的 trivial `__init__` 外）一律不 SROA；给 callee 标 `@noesc` 只改 verdict，不删该分配。
>
> **设计分工**：SROA 只拆「纯局部」对象（单不可变槽 + 常量标量字段读写）；**整体传 call 的对象由栈分配（步骤 3）解决，这不是 SROA 的职责**。call 实参对象保持完整形态传参，栈分配把它的存储从堆挪到栈，而非像 SROA 那样拆成标量。

---

## 1. 逃逸判定（escape.c）

- **判定对象**：分配点 `OP_NEW` / `OP_BUILD_TUPLE`，以及函数参数。 verdict 记在 `KlrInsn.escape` / `KlrParam.escape`。
- **两档**：`KLR_ESC_NONE`（no-escape）/ `KLR_ESC_GLOBAL`（escapes）。只升不降，沿「对象流入的值」反向传播到不动点。
- **只跟踪能持引用的值**（`is_tracked`）：reg / 局部槽 / 参数，且 `klr_type_may_ref(ts)` 为真。标量（int/float/bfloat16/bool/enum）不跟踪——读对象里的 int 字段不会令对象逃逸。

### 1.1 各 opcode 对实参对象的作用（classify_oper）

| opcode | 规则 |
|---|---|
| `OP_MOVE` | 源对象流入目标槽；槽逃逸则对象逃逸。目标非 tracked → 对象 GLOBAL |
| `OP_IR_PHI` / `OP_BUILD_TUPLE` / `OP_IR_CAST` | 对象流入结果，结果逃逸则对象逃逸（`flow_into`） |
| `OP_IR_SELECT` | operand0 仅测真值；其余 operand 流入结果 |
| `OP_GET_FIELD` / `OP_SEQ_GET*` | operand0 对象：读结果保持对象存活（结果逃逸→对象逃逸）；字段/索引只读 |
| `OP_SET_FIELD` / `OP_SEQ_SET*` | **operand2（被存入值）一律 GLOBAL**（进堆）；operand0 容器不决定自身；operand1 键可能被容器保留 |
| `OP_GLOBAL_SET` | operand1 GLOBAL |
| `OP_RET` | 返回对象 GLOBAL（离开函数） |
| `OP_LEN` / `OP_HASH` / `OP_PRINT` | 只读，不升 GLOBAL |
| `OP_IR_CALL` / `OP_CALL` | 见 1.2 |
| 其他 | 保守 GLOBAL |

### 1.2 调用实参（classify_call_arg）

- **本模块可见 callee**（`resolve_callee`：同模块、非 opaque、参数个数匹配、无 tp_args）：实参取 callee 对应参数的 verdict（跨过程边）。`@noline` 只禁内联优化，函数体对逃逸分析仍可见；空体 Koala 函数同样可分析（参数判 NONE）。
- **opaque callee**（`@native`/`@intrinsic` / 跨模块 / intf / 函数值 / 泛型 clone）：实参一律 GLOBAL，**除非**该参数位被 `@noesc` 覆盖（`call_arg_is_noesc`：本地 `KlrParam.noescape` 或跨模块 `KlrExtFunc.noesc_mask`）。
- **opaque 的判据是标记，不是函数体形态**：`KlrFunc.opaque` 由 irgen 对 `@native`/`@intrinsic` 函数设置（含合成 `__eq__/__ne__/hash/fmt` 桩——它们按 `@native` 空体生成）。即使带 Koala fallback 体（`@native` + body），其真实实现可能在运行时，体内容对参数判定不作数。

### 1.3 参数 verdict（record_func）

- **非 opaque 函数**：一律取传播图不动点 verdict（`verdict()`）。参数无节点 = 体内只读 = NONE，**与是否存在下游 caller 无关**（曾因「按节点是否存在」误判为 opaque 而产生顺序依赖缺陷，2026-12-24 修复）。
- **opaque 函数（`@native`/`@intrinsic`）**：**绝不读函数体**，只两条来源——`@noesc` 参数 NONE；其余保留类型默认（`klr_func_add_param`）：标量 NONE，引用 GLOBAL。
- `@noesc` 可与 `@native` 或 `@intrinsic` 组合（任意顺序，须分行写）；`@intrinsic` 仅限 `std/builtin`、`std/prelude` 包。

### 1.4 保守限制（均偏保守）

- 存入字段/元素一律逃逸，**即使容器本身不逃逸**。
- 流入 callee 返回值的对象逃逸。
- 把对象交给本 pass 看不到的 native/方法（identity、hash、len、contains、str/fmt/print、运算符、intf 上转）逃逸——其中 `OP_LEN/OP_HASH/OP_PRINT` 已建模只读除外。

---

## 2. SROA 适用（sroa.c）—— 比 NONE 更严

**前提**：分配点判 `KLR_ESC_NONE`。在此之上还要满足以下全部 use 约束，否则保持堆分配。

### 2.1 class 对象（OP_NEW）

- 新鲜对象**恰好一次** move 进一个**不可变**局部槽（`def_count == 1`）。
- **至多一次 call**，且必须是**本类 trivial `__init__`**：
  - `num_opers == 2`（仅 callee + self），self 直接是 alloc，无 `tp_args`；
  - `simple_init`：单基本块，仅「常量标量字段存 self」+ `ret void`（或空体）。
  - 该 `__init__` call 被折叠删除（常量默认值并入分配点）。
- 槽**仅**经 `OP_GET_FIELD` / `OP_SET_FIELD` 读写，字段是常量 `KLR_VALUE_FIELD` 且**标量类型**（int/float/bool）。
- **任何其他 use（尤其作为实参传入别的 call）→ 不 SROA。**

### 2.2 tuple（OP_BUILD_TUPLE）

- 非变参形式（`num_args == 0`；变参 form 的 opers 不是普通元素）。
- 恰好一次 move 进一个不可变槽。
- **任何 call 作用于 tuple → 不 SROA**（tuple 无 ctor，**没有** `__init__` 例外）。
- 槽**仅**经 `OP_SEQ_GET` 只读：常量、在范围内下标，且元素标量类型。每个访问元素取 build 点的不可变快照。

### 2.3 关键：call 实参不归 SROA，归栈分配

- 对象/tuple **整体作为实参传入调用**（除 class 的 trivial `__init__` 外）**一律不 SROA**——拆散成标量后无法再整体传参。
- 因此：**即使 callee 标 `@noesc` 令对象判 NONE，只要它整体传 call，SROA 仍不拆**。NONE 只是「不逃逸到全局/被保留」，不等于「可标量替换」。
- **这是设计分工，不是缺陷**：call 实参对象须保持完整形态传参，由**栈分配（步骤 3）**把存储从堆挪到栈来解决；SROA 只负责纯局部对象的标量替换。二者互补，不重叠。
- 常量 tuple（`klr_const_tuple`）是常量池共享对象，非分配点；其常量下标读在 const-copy-prop 折叠，不走 SROA。

---

## 3. 推论：`print(p)` 标 `print` 无当前收益

`print(p)` 下降为：

```
%0 = new @Point
%p = local ... ; move %p, %0
set_field %p, x, ... ; set_field %p, y, ...
%3 = build_tuple, %p
call @print [std/prelude], %3 tuple[Point], ' ', '\n'
```

- `%3` 是 **call 实参** → tuple 传 call **不 SROA**（2.2）。即便给 `print` 标 `@noesc(objs)` 使 `%3` 判 NONE，SROA 仍不拆 `%3`。
- Point `%0` 的槽 `%p` 被 `build_tuple` 占用（非纯字段读写）→ Point 也**不 SROA**（2.1）。
- p 经 `build_tuple` 存入堆 tuple，实际仍被堆对象持有。标 `@noesc` 仅改 verdict，**不删分配，当前（步骤 2）零收益**。
- 收益要到**步骤 3 栈分配**：NONE 且整体传 noescape callee 的对象/tuple 改栈分配（须无协程挂起、GC 可作根扫描）。

> 同理 `bench/alloc_escape.kl` 的 `len(str(p))`：Point 经 `str(p)` = `OP_STR`（调 `to_str`）逃逸，需另行在 escape.c 建模 `OP_STR` 只读（`to_str` 是用户代码，有一般性健全性 caveat），与标 `print` 无关。

---

## 4. 各步骤救的对象（分工）

| 步骤 | 救的对象 | 状态 |
|---|---|---|
| 4a native 逃逸摘要 | 让只读 native 实参判 NONE（开闸），是 2/3 的前提 | ⏳ |
| 2 / 2b SROA | NONE + 单不可变槽 + 常量标量字段读写（class 可含 trivial `__init__`；tuple 只读） | ✅ |
| 3 栈分配 | NONE 但 SROA 拆不掉的：引用字段 / phi / 多槽 / **整体传 noescape call** | ⏳ |
| 5 JIT 屏障消除 | 已栈分配对象的写屏障 | ⏳ |

---

## 变更记录

- 2026-12-24：建档，精确记录 escape 判定与 SROA 适用规则；明确「NONE ≠ 可 SROA」，纠正「标 print 即可 SROA 拆散 call 实参 tuple」的错误路径；确立设计分工——**call 实参对象归栈分配（步骤 3），SROA 只拆纯局部对象**。
- 2026-12-24：修复参数判定顺序依赖缺陷（`record_func` 改按函数而非按节点判定）；新增 `KlrFunc.opaque` 标记，native/intrinsic 参数 verdict 只来自 `@noesc` 或类型默认、绝不读函数体；`@noesc` 放宽到可配 `@intrinsic`。新增 golden：`test_escape_intrinsic_noesc{,_nocaller}.kl`、`test_escape_readonly_nocaller.kl`、`test_escape_stub_args.kl`。