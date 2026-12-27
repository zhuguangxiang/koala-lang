# gh-177. range.index 实现与声明不符：按位置取元素而非查值位置，窗口参数被忽略

← 返回 [问题列表](../issues.summary.md)

- [x] 1. `range.index` 实现与声明不符：绑定成「按位置取元素」（与 `__getitem__` 同源），忽略 `start`/`end` 窗口参数；声明语义为查值位置、不存在返回 -1（2026-12-27 已修：`_range_index` 重写为 O(1) 查值，方向守卫 + uint64 防溢出 + 窗口归一化）
- [x] 2. `range.count` / `__contains__`（`in`）/ `__getslice__`（`r[a:b]`）声明 @native 但未实现，调用即 panic "not implemented"（2026-12-27 已修：`_range_count` 复用 index 判存返回 0/1；`_range_contains` 全窗口 index→bool；`_range_getslice` 套 `slice_adjust`/`slice_count`，`new_end=new_start+count*new_step` 构造子 range，正/负步长与空切片均正确；新增 `test_range_ops.kl`）
- [x] 3. `test_range_2.kl` 长期假绿（CHECK 碰巧匹配 traceback 文本）；项 1 修复后需去掉 `not` 并强化 CHECK（2026-12-27 已修：去 `not`，CHECK 锚定真实输出，补窗口/负步长/空 range/边界用例）

---

### 详细描述

<details>
<summary><b>🔍 现象与最小复现</b></summary>

```kl
let r = range(0, 10, 2)   // 0, 2, 4, 6, 8
print(r.index(4))         // 实际 8（位置 4 的元素）；按声明应为 2（值 4 的位置）
print(r.index(5))         // 实际 panic "range index out of range"（main 内未捕获 → exit 253）；应返回 -1
print(r.index(4, 0, 2))   // 实际 8，窗口 [0,2) 被静默忽略；应返回 -1（位置 2 不在窗口内）
print(r.count(4))         // panic: func 'range::count' is not implemented!
print(4 in r)             // panic: func 'range::__contains__' is not implemented!
let s = r[1:3]            // panic: func 'range::__getslice__' is not implemented!
```

</details>

<details>
<summary><b>🧬 根因</b></summary>

声明（`libs/std/builtin/range.kl:58-62`）：`index(value, start = 0, end = -1)` —— "Return the index of `value` in the range, restricted to `[start, end)` ... Return `-1` if the value is not present"，即**查值位置**（API 文档同此语义）。

实现（`src/objects/rangeobj.c:90-102`）：`_range_index` 只用 `args[0]`，调 `kl_range_index`（46-62 行：`start + index * step`，越界 panic）——这是**按位置取元素**的 helper，与 `__getitem__`（104-125 行）同逻辑（还少了负索引支持）。`ASSERT(nargs == 3)` 但窗口参数 `args[1]`/`args[2]` 完全未用。

`range_methods[]`（127-133 行）只绑定 len / empty / `__getitem__` / index 四个；`__getslice__` / `__contains__` / count 声明 @native 却无绑定，落到 "not implemented" 兜底。

</details>

<details>
<summary><b>💥 影响：test_range_2.kl 长期假绿</b></summary>

该测试按声明语义编写（`r.index(4)` → 2、`r.index(5)` → -1，`CHECK: 2` / `CHECK: -1`），**期望正确、实现错误**。它一直「通过」靠两个巧合：

1. 旧退出码模型：panic 后仍 exit 0，lit 不判失败；
2. filecheck 碰巧匹配 traceback 文本：`CHECK: 2` 命中 traceback 里的文件名 `test_range_2.kl`，`CHECK: -1` 命中 traceback 回显的源码注释 `// Should print -1`——断言的根本不是程序输出。

退出码修复（issue-8/60）后其 RUN 行加了 `not`，仍靠碰巧匹配通过。2026-12-27 退出码收尾时追问「为什么返回非 0」发现。

</details>

---

### 修复方案

<details>
<summary><b>🛠 修法（三项均已于 2026-12-27 实施）</b></summary>

1. `_range_index` 重写为查值语义，O(1) 无需遍历：`pos = (value - r.start) / r.step`，要求 `(value - r.start) % r.step == 0` 且 `0 <= pos < len` 且落在 `[start, end)` 窗口内（`end = -1` 查到末尾），满足返回 pos，否则 -1；注意 int64 减法溢出（uint64 运算或先判界）。
2. 补 `__getslice__` / `__contains__` / count 的 native 实现：count 复用成员判定返回 0/1（range 元素唯一）；`__contains__` 同判定；`__getslice__` 生成子 range（参考 list 切片语义）。
3. `test_range_2.kl`：项 1 修复后**去掉 `not`**，CHECK 强化为锚定真实输出（避免再被 traceback 文本碰巧满足）；补窗口参数、负步长、空 range、边界值用例。

</details>

<details>
<summary><b>✅ 实施与验证（2026-12-27）</b></summary>

- 项 2：`src/objects/rangeobj.c` 新增 `_range_count`（复用 `_range_index`，range 元素唯一 → 0/1）、`_range_contains`（全窗口 `[0,-1)` 调 index → bool）、`_range_getslice`（`slice_adjust` 归一化 + `slice_count` 计数，`new_start=rstart+start*rstep`、`new_step=rstep*step`、`new_end=new_start+count*new_step`，对正/负步长恰给出 count 个元素，空切片 `count==0` 自然得空 range）；`range_methods[]` 补 `count`/`__contains__`/`__getslice__`。`range.kl` 三者声明本已存在，无需改。
- 切片语义与 Python 对齐：`range(0,10,2)[1:3]==range(2,6,2)`、`[::2]==range(0,12,4)`、`[::-1]==range(8,-2,-2)`。
- 新增 `test/test-run/test_range_ops.kl`（count/`in`/切片/反转迭代/负步长/空 range，CHECK 全锚定 `{{$}}`，双 RUN 覆盖 JIT/解释器）。
- 三套全量回归（debug/release/asan）：**lit 784 passed / 3 unsupported / 0 failed**，ctest 18/18（debug/release）、17/17（asan），0 份 ASan 报告。

</details>

<details>
<summary><b>🧪 建议新增测试</b></summary>

- `r.index`：命中 / 未命中 / 窗口限制 / 负步长 / step 不整除 value / 空 range / 首尾元素；
- `in` / `count` / `r[a:b]`：基本用例与越界；
- 三套全量回归。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- 发现于 issue-8/60 退出码收尾（2026-12-27）；`test_range_2.kl` RUN 行的 `not` 是当时的临时适配，本单修复后须回退。
- GitHub: zhuguangxiang/koala-lang#177。

</details>