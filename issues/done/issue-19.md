# 19. dict 常量键应在编译期合并

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2027-01-01）—— 在 `emit_ir_map` 收集完键值后、发 `seq.set` 前按原算法规格重写编译期去重：仅合并常量键，首次出现占位、末值生效；dict 仍 `new` + `__init__` 运行期新建（绝不进常量池）。三套回归 debug/release/asan lit 760 过 / 3 unsupported / 0 失败，ctest 18/18/17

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
<summary><b>✅ 已实现（2027-01-01）</b></summary>

接入点取 `emit_ir_map`（`src/parser/irgen.c`）：在第一个循环按源码顺序求值完所有键值之后、发射 `seq.set` 之前，加一趟**原地压缩去重**，再按压缩后的条目数发 `seq.set`。dict 依旧 `new @dict` + `call @dict:__init__`，绝不进常量池。

按原算法规格重写两个 static 辅助函数（置于 `emit_ir_map` 前）：

- `is_mergeable_key`：白名单 `which ∈ {INT, UINT, FLT, BFLT16, BOOL, STR, TUPLE, RANGE}`（新增 BFLT16，与运行期 `is_float` 对齐）；排除 list/map/对象键。
- `mergeable_key_equal`：浮点（FLT/BFLT16）用 `==` 且忽略位宽（`0.0 == -0.0` 合并、`NaN` 永不合并）；其余要求 `which` 相同，INT/UINT 比 `len`+`ival`，STR 先比 intern 指针再回退 `memcmp`，TUPLE/RANGE 递归逐元素、任一元素不可比则整体判不等。保守——判不等只少合并、不误合并。

约束全部满足：

1. **只合并常量键**；对象键（自定义 `__hash__`/`__eq__`）保留逐条 `seq.set`，运行期仍按用户判等决定条目。
2. 键值已在去重前按源码顺序求值，去掉重复 `seq.set` **不丢任何副作用**；用户 `hash()` 异常照常逐条传播（`test_dict_hash_error.kl` 不受影响）。
3. 与 [#18](issue-18.md) 对齐：bool/int 异类型键判不等、各自保留（`which` 相同才合并）。

</details>

<details>
<summary><b>🧪 回归与测试</b></summary>

- 新增 `test/test-run/test_dict_const_key_merge.kl`：NaN 不合并、int/float 与 bool/int 跨类型不合并、对象键编译期不合并（运行期 `__eq__` 仍归并）、重复键的值副作用按源码顺序全部求值。
- 更新 `test/test-run/test_dict_dup_key.kl`：21 条 `seq.set` → 14 条（编译期合并），运行期输出不变。
- 更新 `test/test-run/test_intern_const_fold.kl`：`{1: x, 3: 4, 1: 5}` 合并为 `{1: 5, 3: 4}`，仍不进常量池。
- 三套回归 debug/release/asan：lit 760 过 / 3 unsupported / 0 失败；ctest 18/18/17。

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

2026-11-21 记录，用户要求后续解决；2026-12-28 更新：原合并算法已删除，方案改为重写；依赖 #18 已结案。2027-01-01 修复：在 `emit_ir_map` 按原算法规格重写编译期去重并归档。

</details>