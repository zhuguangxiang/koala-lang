# 94. phi coalescing 把常量当空区间，导致两个循环的累加器被合并到同一个 local

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复并验证（2026-12-26）：常量按 phi copy 落点计算真实区间 `[min-1, max)`，共享常量不再错误桥接两个活跃范围交错的 phi；新增 `test/test-run/test_phi_const_coalesce.kl`（6 场景双 RUN），debug/asan 全量回归双绿

> 来源：`docs/Koala_TODO.md` §92（2026-11-12，待修）
>
> 发现于「kw 传位置参数」的回归验证，**与 kw 无关**：全部复现都只用纯位置实参和字面量。

---

### 详细描述

<details>
<summary><b>1️⃣ 症状：同一函数里两个 for-each 循环，第一个累加器的值被清零</b></summary>

最小复现（`a`、`b` 都以 `0` 初始化）：

```kl
func main() {
    var a = 0
    for i in range(3) { a = a + i }
    print(a)          // VM: 3    SSA: 0   ← 错
    var b = 0
    for i in range(3) { b = b + i }
    print(b)          // VM: 3    SSA: 3
}
```

**不是 range 的问题**：把两个 `range(3)` 都换成 `[0, 1, 2]` 一样错；只换其中一个也错。最初误以为是「连续 range 循环」，实测与迭代器种类无关。

</details>

<details>
<summary><b>2️⃣ 触发条件矩阵（VM 全部正确，下表只列 SSA）</b></summary>

| 变体 | 第一个累加器初值 | 第二个初值 | 循环数 | SSA 输出 | 结论 |
|---|---|---|---|---|---|
| 基准 | `0` | `0` | 2 | `0 3` | 错 |
| 两个 `var` 都提到最前 | `0` | `0` | 2 | `0 3` | 错，与 `var` 位置无关 |
| 只改第二个初值 | `0` | `7` | 2 | `0 10` | 错，**只有第一个初值起作用** |
| 只改第一个初值 | `5` | `0` | 2 | `8 3` | 对 |
| 两个都非 0 | `5` | `7` | 2 | `8 10` | 对 |
| 同一个累加器贯穿两个循环 | `0` | — | 2 | `3 6` | 对（原记录 `3 9` 为笔误，3+0+1+2=6） |
| 两个循环共用一个累加器、末尾才 print | `0` | — | 2 | `6` | 对 |
| 换成两个 `while` 手写循环 | `0` | `0` | 2 | `3 3` | 对 |
| 三个循环三个累加器（list 字面量） | `0` | `0` | 3 | `3 3 3` | 对，块布局变了 |

**更硬的症状**：第一个循环用 list、第二个用 range 时**直接编译崩溃**：

```kl
func main() {
    var a = 0
    for i in [0, 1, 2] { a = a + i }
    print(a)
    var b = 0
    for i in range(3) { b = b + i }
    print(b)
}
```

```text
cgen.c:1426: Why goes here?      // fill_mach_insn() 的 default: UNREACHABLE()
```

</details>

<details>
<summary><b>3️⃣ 直接证据：de-ssa 之后 `b` 的 local 声明消失，`b` 的 phi copy 落在 print 之前</b></summary>

`koalac --ssa --dump=ssa` 的 de-ssa 输出（节选，基准复现）：

```text
%bb0(entry):
      %lc.i.phi.0 = local int64
      %lc.i.phi.0 = local int64
      move %lc.i.phi.0 int64, 0 int64
      %lc.a.phi.0 = local int64
      move %lc.a.phi.0 int64, 0 int64      // 只有 a 的 local，b 的没有了
      jmp label %bb1
...
%bb3(loop-end):                            // 第一个循环的出口
      move %lc.i.phi.0 int64, 0 int64
      move %lc.a.phi.0 int64, 0 int64      // ← b 的 phi copy，把 a 清零了
      %3 = build_intern @tuple, %lc.a.phi.0 int64
      call @print ...                    // 于是打印 0
      jmp label %bb4
...
%bb5(loop-body):
      %5 = add %lc.a.phi.0 int64, %lc.i.phi.0 int64   // 第二个循环也在用 a 的 local
```

SSA 层本身是**对的**（`%a.phi.0` 与 `%b.phi.0` 是两个不同的 phi，各自 `phi 0, %backedge`）。**错在 de-ssa / coalescing**：`b` 被并进 `a` 的 congruence class。

对照：把初值改成 `5` / `7`（正确的那一档），de-ssa 输出里 `%lc.a.phi.0` 与 `%lc.b.phi.0` 是**两个独立 local**，`move %lc.b.phi.0, 7` 同样落在 `%bb3`，但因为不共享槽位所以无害。

</details>

---

### 修复方案

<details>
<summary><b>🧠 根因推断（已施工验证）</b></summary>

- `src/parser/opt/phi_coalescing.c:108` 的 `_build_interval()` 给常量 `start = 0`，`:77` 的 `_build_interval_end()` 对常量直接 `return 0` —— 常量的活跃区间是**空区间 `[0, 0)`**。
- `:181` 的 `_intervals_overlap()` 是 `a->start < b->end && b->start < a->end`。代入常量（`start == end == 0`）恒为 false，**常量与任何区间都不干涉**。
- `:386` 的 `klr_coalesce_run_analysis()` 对每个 phi 的**每个** incoming operand 都调 `_try_merge()`，常量 operand 也不例外。于是「所有以同一个常量对象为 incoming 的 phi」都并到那个常量的 class 里。`0` 是共享的同一个 `KlrValue`，所以 `a.phi.0` 和 `b.phi.0` 被判定可合并 —— 而它们的真实活跃范围在 `%bb3` 的 print 处是重叠的（`b` 定义时 `a` 还活着）。
- 这正好解释上面矩阵的全部现象：初值不同 → 不同常量对象 → 不合并 → 正确；只有第一个初值为 0 也照样错（`b` 并进零 class 即可）；三个循环时块布局变化使线性区间真的重叠，反而被拦住。
- **附带问题**：线性区间模型 `[def_pos, last_use_pos)` 按指令序号铺平，**不考虑 CFG**，也不把「phi copy 实际插在前驱块的什么位置」计入 incoming 值的活跃范围。即使修掉常量这一条，循环出口块里带其他代码时仍可能有别的漏判。

</details>

<details>
<summary><b>🛠 方向（已定：方向一）</b></summary>

- **方向一（采用）**：给常量算出真实区间（延伸到每个 phi copy 的落点，即 `pred->last_pos`）；
- 方向二（否决）：不让常量参与 coalescing —— 实测会误伤合法合并：`test-ir/test_ssa_parallel_copy.kl` 的 `swap` 里，同一变量的两个 phi（`a.phi.0`/`a.phi.1`）正是经由共享常量 `1` 桥接合并的；一刀切跳过常量后变成跨变量交叉 class，critical edge 多拆一个块、多一组 copy，该测试 CHECK 失配（语义仍正确但代码质量劣化）。

</details>

<details>
<summary><b>✅ 修复记录（2026-12-26）</b></summary>

- `src/parser/opt/phi_coalescing.c` 新增 `_const_interval()`：常量只被 phi operand 读取（普通指令里是立即数，不读 local），区间取所有 phi 使用点 `pred->last_pos` 的 `[min-1, max)`；无 phi 使用保持空区间 `[0, 0)`。`_build_interval()` 常量分支改走该函数。
- 效果：issue-94 里常量 `0` 的区间横跨 `bb0` 出口到第一个循环出口，与 `a.phi` 的活跃范围重叠，`b.phi` 经由 `0` 的合并被 `_check_interference()` 拦下；`swap` 里常量 `1`/`2` 只在入口边使用、区间极短，桥接合并保留，`test_ssa_parallel_copy.kl` 原样 CHECK 通过。
- 验证：三个错误档 + 崩溃档全部输出正确（VM/SSA 一致）；de-ssa dump 确认 `%lc.a.phi.0` 与 `%lc.b.phi.0` 独立；debug 全量 lit 752 通过/1 不支持/0 失败 + C 18/18，asan 全量 lit 752/1/0 + C 17/17（含泄漏检查）。
- 遗留（另题，不在本单）：线性区间模型不感知 CFG、phi copy 落点不计入 incoming 活跃范围的一般性问题。

</details>

<details>
<summary><b>📌 测试覆盖（已补）</b></summary>

- 新增 `test/test-run/test_phi_const_coalesce.kl`：基准（0/0 双 range）、`b=7` 档、var 提前档、list+range 崩溃档、同一累加器贯穿两循环（防过度修复）、函数符号常量档，共 6 场景，两条 RUN（默认 + `--ssa`）。
- `test/test-run/test_kw_range.kl` 保持每函数一个循环（各 kw 形态隔离仍有价值），文件头过时注释已更新为指向本单与新测试。
- `test/test-ir/test_ssa_parallel_copy.kl` 未改动，作为「常量桥接合法合并」的守门用例原样通过。

</details>

<details>
<summary><b>🔗 关联</b></summary>

同在 `phi_coalescing.c` 的已修问题：嵌套 for-each + if 的 `move` 放错块（本轮之前已修）。

de-ssa critical-edge 问题**已解决**（原记录写作「待议」，系旧版代码状态）：`_split_edge()` + `_place_edge_copies()` + `_emit_parallel_copy()`（`1f1118cb` 引入），由 `test_ssa_parallel_copy.kl` 覆盖。

「线性区间不感知 CFG」遗留项已构造出真实复现并立单 [gh-161](../issue-gh-161.md)（LICM 提升值跨回边活跃被漏判干涉，`--ssa` 结果错误）。

</details>