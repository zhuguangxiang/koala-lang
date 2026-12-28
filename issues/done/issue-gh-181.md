# gh-181. de-ssa phi copy 提到 branch 前覆盖分支条件：-O 下 while j<n && !flag 循环体不执行

→ [返回索引](../issues.summary.md)

- [x] 修复 `phi_coalescing.c`：copy 落点避开 terminator 读取的 class local（方案 A，拆边）—— **已修复（2026-12-28）**：新增 `_term_reads_copy_dst`，`_place_edge_copies` 的 hoist 判定与 `one_target` 路径均检查 terminator 读取，冲突时改走 `_split_edge` 拆边；`_split_edge` 支持双目标相同 branch 的多条边
- [x] 新增回归用例 —— **已完成**：`test/test-run/test_phi_coalesce_branch_cond.kl`（默认 / `-O` / `KOALA_JIT=0 -O` 三 RUN）、`test/test-ir/test_ssa_branch_cond_copy.kl`（de-ssa dump 检查拆边块与 branch 条件 intact）
- [x] 全量回归 + plot 验证 —— **已完成**：debug / asan lit 各 743 过 / 4 unsupported / 0 失败，ctest 18/17 全过；plot `wombat build -O --force` 后 `wombat test` JIT 开 / `KOALA_JIT=0` 均 27/27

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/181

---

### 详细描述

<details>
<summary><b>1️⃣ 现象（2026-12-28 实测）</b></summary>

`koala-libs/koala/plot` 用 `wombat build -O --force` 构建后 `wombat test plot` 3/27 文件失败
（`test_artists.kl` 7 例、`test_hist.kl` 10 例、`test_pyplot.kl` 1 例），全部是 histogram：
**所有样本落进最后一个 bin**（`[0.5,1.5,2.5,3.5]` 分箱得 `[0,0,0,4]`，应为 `[1,1,1,1]`）。
不带 `-O` 构建 27/27 全过；JIT 开/关结果相同（缺陷在编译期 de-ssa，非 JIT）。
触发形状是 `hist.kl` 的分箱查找循环 `while j < nb - 1 && !found`（nb 动态）。

</details>

<details>
<summary><b>2️⃣ 最小复现（纯整数、无依赖）</b></summary>

```kl
func f(nb int) int {
    var b = nb - 1
    var j = 0
    var found = false
    while j < nb - 1 && !found {
        if j == 0 {
            b = j
            found = true
        }
        j = j + 1
    }
    return b
}
func main() { print(f(4)) }
```

修复前：`koala` → `0`（正确）；`koala -O` → `3`（错误，循环体一次未执行）。
修复后：默认 / `-O` / `KOALA_JIT=0 -O` 均 `0`。

</details>

<details>
<summary><b>3️⃣ 根因（copy 落点，非干涉判断本身）</b></summary>

SSA/SCCP/GVN/LICM 各阶段 IR 均正确。de-ssa 把入口比较 `%1`、`&&` 短路合并 phi
`land.phi.0@bb2`、循环头 phi `found.phi.1@bb3` 合并进同一 class local `%lc.found.phi.1`
（合并按 Boissinot 支配+活跃性规则是允许的：`land.phi.0` 不 live-in bb3）。出错在 copy 放置：

- `_place_edge_copies`：bb2 有两个后继 bb3/bb8，只有 bb2→bb3 边需要 copy `found = false`，
  而该 class 在 bb8 方向不活跃（`_class_live_on_edge` 为 false）→ `hoist = true`，copy 提进 bb2。
- `_builder_at_exit`：冲突扫描循环 `insn != term` **唯独不检查 terminator**；
  分支条件是 phi（非本块 insn）时 anchor 落在 term 前，`move %lc.found.phi.1, false`
  插在 `branch %lc.found.phi.1` 之前 → 分支读到被覆盖的 `false`，循环体永不执行。
- 正确做法：terminator 读取了 copy 目标 local 时，copy 不能留在 pred，应走已有的
  `_split_edge` 拆出 `phi-copy` 块。
- 附注：`_value_live_out` 不统计本块 terminator 的读取，`_const_interferes`
  （issue-94 规则）同样依赖它，属同一缺口；方案 A 在落点侧拦截，不动干涉判断。

</details>

<details>
<summary><b>4️⃣ 边界与影响</b></summary>

- 常量上界（`j < 3`）不触发：SCCP 把入口条件折成常量 `true`，branch 不读可被覆盖的 local。
- `found == false` 写法同样触发（非 `!` 运算符问题）；改用 `break` 的版本正确（无 flag phi）。
- 影响**所有**用 `-O` 编译、含「动态上界 `while ... && !flag`（flag 在嵌套 if 中置位）」
  形状的包，plot/histogram 只是首个受害者。
- 关联：gh-161（CFG 干涉）、issue-94（常量 copy 覆盖）同族；本单是 copy 落点侧的残留缺口。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方案 A（用户裁定）：改 copy 落点，不动干涉判断 —— 已实施</b></summary>

`src/klr/ssa/phi_coalescing.c` 三处：

1. 新增 `_term_reads_copy_dst(ctx, pred, copies)`：terminator 的任一值操作数经
   `_loc_of` 改名后命中某 copy 的 `dst` 即为冲突（读侧逻辑镜像 `_copies_clash`）。
2. `_place_edge_copies` 多后继 hoist 判定末尾：`if (hoist && _term_reads_copy_dst(ctx, pred, &all)) hoist = false;`
   → 走已有拆边路径；`one_target` 路径同样检查，冲突时拆边（覆盖双目标相同的 branch）。
3. `_split_edge` 支持 pred→succ 多条边（双目标相同 branch）：循环 `klr_find_edge`
   把全部边移入 mid，两条路径都执行 copy。

代价：多一个中转块、该 branch 失去 compare-branch 融合（仅性能）。合并结果不变。
修复后 de-ssa：bb2(logical-end) 只剩 `branch %lc.found.phi.1`，三条 copy 全部移入
拆边块 bb3(phi-copy) 再 jmp 到 while-body。

</details>

<details>
<summary><b>🧪 回归用例与验证 —— 已完成（2026-12-28）</b></summary>

- `test/test-run/test_phi_coalesce_branch_cond.kl`：最小复现 f/g 两函数，
  默认 / `-O` / `KOALA_JIT=0 -O` 三 RUN，期望 `0 0 1 0`，三模式全过。
- `test/test-ir/test_ssa_branch_cond_copy.kl`：de-ssa dump 检查 bb2 仅剩 branch、
  拆边块 bb3(phi-copy) 承载 `found = false` copy，filecheck 通过。
- 全量回归：debug lit 747 测试 743 过 / 4 unsupported / 0 失败 + ctest 18/18；
  asan lit 743 过 / 4 unsupported / 0 失败 + ctest 17/17。
- plot 验证：新工具链 `wombat build -O --force` 后 `wombat test`
  JIT 开 27/27、`KOALA_JIT=0` 27/27；histogram 复现 `[1,1,1,1]` 正确。
- 排查插曲：`koala` 驱动经 PATH `posix_spawnp` 调 `koalac`，验证时须把新构建的
  bin 目录置于 PATH 最前（或先 install），否则实际跑的是旧安装版编译器。

</details>