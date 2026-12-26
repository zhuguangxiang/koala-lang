# gh-161. phi coalescing 线性区间不感知 CFG：跨回边活跃值漏判干涉，--ssa 结果错误

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-12-26）：干涉判断改为 CFG（支配 + 活跃性，Boissinot），跨回边活跃值不再漏判；并修复实现中过期 repr 触发自合并导致的不动点死循环。`-O2`（真实 SSA）结果与 VM 一致，`./test-debug.sh`/`./test-asan.sh` 双绿

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/161
>
> 来源：issue-94（gh-70）修复时标注的遗留项「线性区间模型不考虑 CFG」，本单已构造出真实复现。

---

### 详细描述

<details>
<summary><b>1️⃣ 症状与最小复现</b></summary>

`--ssa` 下结果错误，默认 VM 路径正确：

```kl
func cond_param(n int) int {
    var s = 0
    var i = 0
    while i < n {
        var t = n
        if i % 2 == 0 { t = t + 1 }
        s = s + t
        i = i + 1
    }
    return s
}
func main() { print(cond_param(3)) }  // VM: 11  SSA: 10
```

n=3: 10≠11，n=4: 17≠18，n=5: 26≠28。n≤2 恰好正确（旧值未被消费）。

</details>

<details>
<summary><b>2️⃣ 根因：线性区间 + LICM 提升 + 「在定义处存储」三者叠加</b></summary>

`src/parser/opt/phi_coalescing.c` 的干涉检查 `_intervals_overlap()` 用线性区间 `[def_pos, last_use_pos)`，位置由 `_assign_coord()` 按**块布局顺序**编号，不感知 CFG：

1. LICM 把循环不变的 `n+1`（`%1`）提升到 preheader（bb1）；它是 if-merge phi `t.phi`（bb5）的 then 边 incoming。
2. `%1` 的真实活跃范围**跨回边**：每轮 bb4(if-then) 出口都要消费它，即 `%1` 在 bb5 入口活着（穿过 bb5→bb2→bb4）。但线性区间止于 bb4 出口，编号小于 bb5 的 phi 定义 → 判不干涉 → `%1` 并入 `t.phi` 的 class。
3. PHASE A1 对非 phi 成员「在定义处存储」进 class local：`move %lc.t.phi.0, %1` 落在 preheader，**只执行一次**；偶数轮路径 bb4 因此没有 copy，读到上一轮奇数轮留下的旧值。

de-ssa dump 证据（`koalac --ssa --dump=ssa`）：

```text
%bb1(preheader):
      %1 = add %n int64, 1 int64
      move %lc.t.phi.0 int64, %1 int64   // ← 只在 preheader 存一次
...
%bb4(if-then):                           // ← 空块，then 边没有任何 copy
      jmp label %bb5
```

「在定义处存储」本身没错，前提是定义块就是 incoming 边的源块；LICM 提升后定义块（bb1）≠ 边源块（bb4），而线性区间恰好把这种跨回边活跃判成不重叠，放行了合并。issue-94 的 `_const_interval()` 建立在同一线性模型上，同样不能保证一般情形正确（常量因 PHASE B 不改写其使用而侥幸无害）。

</details>

<details>
<summary><b>3️⃣ 已排除的形状（VM/SSA 一致，留档 /tmp/cfgiv/）</b></summary>

- 循环内 `y = x; x = x + 1`（旧值跨回边）、三变量轮换、斐波那契 prev/cur、嵌套循环改写外层值；
- 循环前定义只在循环头使用 + break、循环头比较用外层值 + 体内 if-merge、跨内层循环存活、exit 块夹在 header/body 之间、两个 while 顺序循环（含 issue-94 的 0/0 形状）；
- `cond_local`（参数先拷贝到局部变量）与 `cond_param_else`（phi 的 else 侧 incoming）恰好正确——块布局/区间端点差异使然，不代表模型安全。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方案 A（推荐）：SSA 支配关系 + 活跃性判干涉</b></summary>

Boissinot 方法：两 SSA 值若干涉，必有一个在另一个的定义点仍活跃。对 x、y 取 def(x) 支配 def(y) 者，**x 在 def(y) 处活跃 ⇔ 干涉**；互不支配则必不干涉。

- 活跃性复用文件内已有的 `_value_live_in()`（沿 CFG 回溯，phi operand 算前驱出口使用，已感知 CFG）；「def(y) 处活跃」= live-in(bb(y)) 或 bb(y) 内 def(y) 之后仍有使用。
- phi 定义点视为所在块开头；常量的「定义点」为其各 copy 落点（前驱出口），v 在任一落点活跃即干涉。
- 改动集中在 `_check_interference()` 换用 `_values_interfere()`；`_assign_coord`/`_build_interval*`/`_const_interval` 线性模型可删，`start/end` 仅留日志或一并移除。
- 需确认支配树 API（仓库有 `c_dominance` 单测与 `--dump=domtree`）。
- 性能：合并时 class 成员两两判活跃，大函数可缓存块入口 live-in 位图（参照 `backend/liveness.c`），当前规模可先不做。

</details>

<details>
<summary><b>🩹 方案 B（过渡）：looptree 延长区间</b></summary>

借 `d09a238e` 的共享 looptree：值在循环头 live-in 则把区间延长到该循环末块出口（LSRA 惯例）。改动小，但只覆盖回边情形，不解决块序与执行序不一致，仍是线性近似。

</details>

<details>
<summary><b>🔬 实现与验证（2026-12-26）</b></summary>

方案 A 已落地于 `src/parser/opt/phi_coalescing.c`：

- 删除 `_assign_coord`/`_build_interval*`/`_const_interval`/`_intervals_overlap`
  及 `start/end` 字段；新增 `ctx->fn`、`ctx->domtree`（`klr_domtree_build`/`fini`）、
  `_def_block`/`_def_later`/`_used_after`/`_value_live_out`/`_const_interferes`/
  `_values_interfere`（支配 + 活跃性）。
- **实现期发现并修复的死循环**：`klr_coalesce_run_analysis` 对每个 phi 只在开头
  取一次 `repr_dst`，逐操作数合并时 `_elect_leader` 可能交换两边、把 phi 类并入
  操作数类，使手里的 `repr_dst` 过期。下一操作数 `dst != src` 但 `_get_class` 同指
  一类，旧区间模型靠「自区间必重叠」侥幸挡住，新模型 `x==y` 返回 false 放行，
  `_union_class(A, A)` 把成员追加到自身再 `vector_fini` 清空成员表，`changed` 恒真
  → 不动点死循环（gdb 实测 `iteration_count` 逾 900 万）；同类成员表被清空又使
  `_class_needs_local` 漏判，触发 `test_phi_const_coalesce` 的 `cls->lc` 断言。
  修复：`_try_merge` 取类后加 `if (cls_dst == cls_src) return false;` 守卫，并在每次
  成功合并后刷新 `repr_dst = _find_repr(op)`。
- de-ssa 实证（`cond_param`，`koalac --ssa --dump=ssa`）：LICM 提升的 `%1 = add %n,1`
  **未**并入 `t.phi` 类，then 边拷贝 `move %lc.t.phi.0, %1` 落在 `%bb3(if-then)`
  每轮执行（修复前只在 preheader 一次）；`s.phi.2` 仍安全合并进 `lc.s.phi.1`，
  无多余 copy/拆块。
- CLI 配套：驱动 `--ssa` 退役，`-O/-O1`→`--opt`、`-O2`→`--ssa`、默认 `-O1`；
  回归用例与 `parse_args.test` 的 `--ssa` 机械迁移为 `-O2`。

</details>

<details>
<summary><b>✅ 验收清单</b></summary>

- [x] 最小复现固化为 `test/test-run/test_phi_cfg_interference.kl`（默认 + `-O2` 双 RUN，n=0..5，3 形状）
- [x] 方案 A 实现（干涉判断换支配 + 活跃性）
- [x] `test_phi_const_coalesce.kl`、`test_ssa_parallel_copy.kl` 原样 CHECK 通过（未改）
- [x] `./test-debug.sh`、`./test-asan.sh` 全量回归双绿（lit 753 通过 + C 测试全过）
- [x] 典型函数 de-ssa dump 前后对比，确认无多余 copy/拆块（then 边拷贝落点正确，`s.phi.2` 仍合并）
- [x] `docs/koala_ssa_opt.md` §2.7 更新干涉判断描述

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [issue-94](issue-94.md)（gh-70，已修复）：常量空区间是本模型的一个特例，其修复备注已标注本遗留项。
- critical-edge 部分**已解决**：`_split_edge()` + `_place_edge_copies()` + `_emit_parallel_copy()`（`1f1118cb` 引入），`test_ssa_parallel_copy.kl` 覆盖，无需再修。

</details>
