# 19. dict 常量键应在编译期合并（原合并算法已删除，需重写）

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复 —— 原合并算法已随 `build_intern` 移除而删除，需在 `emit_ir_map` 去重或重写；依赖的 [#18](done/issue-18.md) 已结案

---

### 详细描述

<details>
<summary><b>🎯 需求</b></summary>

dict 字面量中重复的**常量**键应在编译期就合并掉，少发 `seq.set`，而不是全部留给运行期 dict 覆盖。

</details>

<details>
<summary><b>🔍 现状</b></summary>

编译期**完全不合并**。Phase 3 后 `{1:"a", 2:"b", 1:"c"}` 发出 **3 条 `seq.set`**（重复的 `1` 出现两次）；改动前的 `build_intern @map, 1,'a', 2,'b', 1,'c'` 同样是 6 个操作数、不去重（`build_intern` 现已移除，此为历史对照）。

即此行为**改动前后一致，不是本轮引入的回退**。

</details>

<details>
<summary><b>📦 原实现（已删除，语义可作重写参考）</b></summary>

**2026-12-28 更新**：下述整套函数已从仓库删除（随 `build_intern` 移除，全仓 grep 零结果），
原「保留并接上」的方案失效；算法规格保留于此，供重写时参考。

原 `src/parser/klr/ir.c` 里的编译期合并逻辑（当时均已写好，但 `klr_const_map` 全仓零调用者）：

- **`klr_const_map`**（ir.c:339）只做两件事 —— 调 `klr_const_merged_list`，再把 `which` 从 `CONST_LIST` 改标为 `CONST_MAP`。
- **`klr_const_merged_list`**（ir.c:297）是真正的算法：按 `key0,val0,key1,val1,...` 遍历，`out` 为写游标**原地压缩**；命中重复键时只覆盖 `items[2*dup+1] = val` 并 `continue`（`out` 不前进），即**首次出现占位、最后一个值生效**，与运行期覆盖语义一致。
- **`is_mergeable_key`**（ir.c:233）白名单：常量且 `which ∈ {INT, UINT, FLT, BOOL, STR, TUPLE, RANGE}`；排除 list/map，因其可变、运行期可能按身份而非内容比较。
- **`mergeable_key_equal`**（ir.c:255）：要求两者 `which` 相同；INT/UINT 比 `len`+`ival`；FLT 直接用 `==` 且**故意忽略位宽**（`0.0 == -0.0` 合并、`NaN` 永不合并，对齐运行期 `_dict_entry_eq_()`）；STR 先比 intern 指针再回退 `memcmp`；TUPLE/RANGE 递归逐元素，任一元素不可比则整体判不等。设计上**保守** —— 判不等只会少合并，不会误合并。

</details>

<details>
<summary><b>🚧 不可达原因（2026-12-28 更新）</b></summary>

- irgen 的 `emit_ir_map` 直接发 `new` + `call @dict:__init__` + 逐对 `seq.set`，不经过常量池。
- 原 `const_copy_prop.c` 的常量 call 折叠分支已不存在（现位于 `src/klr/opt/const_copy_prop.c`，
  `do_fold` 对带 CONST 标记的 call 直接 return 0），合并算法本体也已删除。

</details>

<details>
<summary><b>✅ 语义已核对</b></summary>

`{1:"a", 1.0:"b"}` 运行期输出 `{1: a, 1: b}`（**不合并**），说明「`which` 必须相同」这条前置检查与运行期一致 —— **koala dict 不像 Python 那样跨类型合并键**。

</details>

---

### 修复方案

<details>
<summary><b>🛠 待办与约束</b></summary>

决定接入点 —— 在 `emit_ir_map` 里对常量键先去重再发 `seq.set`，或按上方原算法规格**重写**
合并逻辑（原实现已删除，无法复用）。

约束：

1. **只能合并常量键**；对象键（自定义 `__hash__`/`__eq__`）必须保留逐条 `seq.set`。
2. 合并**不得吞掉用户 `hash()` 抛出的异常**，也不得改变条目求值顺序带来的副作用。
3. [#18](done/issue-18.md) 已结案（2026-12-20）：bool/int 异类型键判不等、各自保留，
   编译期合并规则与之对齐即可（`which` 相同才合并）。

</details>

<details>
<summary><b>🔗 关联：删除决定已成事实（2026-12-28 更新）</b></summary>

原记录要求撤销 `docs/Koala_TODO.md` §27 对 `klr_const_map` / `klr_const_merged_list` /
`is_mergeable_key` / `mergeable_key_equal` 的删除决定，改为「保留并接上」。
实际该整套函数已随 `build_intern` 移除而被删除（`docs/Koala_TODO.md` 亦已删除），
「保留并接上」不再可行；如需编译期合并，按原算法规格重写。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-21 记录，用户要求后续解决；2026-12-28 更新：原合并算法已删除，方案改为重写；依赖 #18 已结案。

</details>