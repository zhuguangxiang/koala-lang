# gh-160. SSA 管线缺少 const_copy_prop.c 的多数常量折叠与编译期诊断

← 返回 [问题列表](../issues.summary.md)

> **本单已并入 [gh-166](../issue-gh-166.md)**（严格对齐 const_copy_prop 超集伞形单，2026-12-26）：
> 一二期成果保留如下，三期剩余项（float div0/mod0、float % 负数语义、对拍用例）在 gh-166 项 1/2 逐项跟踪实现。
> 本单关闭（superseded，非修复完成），本页保留历史记录。

- [x] 一期：`kl_ssa_opt` 在 SSA 构建前补跑 `const_copy_prop` pass，消除 `-O1`/`-O2` 编译期诊断差异（含 pm 拆分防重复报错、errors 短路、isel 绕行复评、双 RUN 报错/折叠对照测试）
- [x] 二期：`fold.c` 改名 `sccp_fold.c` 原地扩展、仅供 SCCP（含二元溢出报错）；`const_copy_prop.c` 与之脱钩；SSA unroll（`unroll_ssa.c`）后的再折叠 + INLINED 诊断豁免（传统 opt 的 `unroll.c`/rsi 不在本单范围）
- [x] 全量回归：一期 `./test-debug.sh` + `./test-asan.sh` 双绿；二期收尾重跑 debug/asan/release 三配置全绿（lit 759 过 / 761 总 / 1 不支持，唯一失败 `test_readline_exit_seq.kl` 为预存 flaky 已立 gh-165；C 测试 debug/release 18/18、asan 17/17，无 sanitizer 报错）
- [ ] 三期：浮点 div0/mod0 折叠对齐 const_copy_prop（SCCP `sccp_fold.c:333/337` 拒折，-O1 按 IEEE 折 Inf/NaN；koala/math INF/NAN -O2 崩溃根因）
- [ ] 三期：浮点 `%` 负结果语义对齐（-O1/前端 Python 风格 `res<0` 调整 vs SCCP/运行时纯 fmod，分裂待拍板）
- [ ] 三期：对照测试补浮点 div/mod 用例（`test_ssa_fold_parity.kl` 现无覆盖）+ math INF/NAN 形态 -O2 回归

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/160
>
> GitHub 镜像先建（2026-12-25），本详情页为后补的本地事实源（2026-12-26），同号同标题。
> 2026-12-26 重开：浮点二元折叠迁移不全（见 4️⃣），三期未做。
> 注意：与存量本地编号 [issue-160](../issue-160.md)（JIT frame clear 开销，GitHub gh-123）**无关**，仅编号撞车。

---

### 详细描述

<details>
<summary><b>1️⃣ 症状与最小复现（2026-12-26 debug 构建实测）</b></summary>

`--opt`（驱动 `-O1`）报错的代码，`--ssa`（驱动 `-O2`）静默通过编译：

```kl
func main() {
    var x = 1 / 0
    print(x)
}
```

```kl
func main() {
    var x = int8(300)
    print(x)
}
```

```text
$ koalac --opt div0.kl   → error: division by zero (2:13)
$ koalac --ssa div0.kl   → 静默通过
$ koalac --opt cast.kl   → error: constant integer overflow in cast: cannot cast from int64 to int8
$ koalac --ssa cast.kl   → 静默通过
```

</details>

<details>
<summary><b>2️⃣ 覆盖差距清单</b></summary>

`kl_optimize`（`opt.c`）第一个 pass 是 `const_copy_prop`（`const_copy_prop.c`，1566 行）；`kl_ssa_opt` 完全不跑它，SSA 侧只有 SCCP（`sccp.c`）+ `fold.c` 覆盖其中一部分：

| 能力 | const_copy_prop.c | SSA 侧现状 |
|---|---|---|
| 除零诊断（`check_int_div_by_zero`） | ✅ 报错 | ❌ SCCP 不折、不报错，留到运行时 |
| 常量 cast 溢出诊断（`check_int/uint/float_const_cast_valid`，含 float16/32/64、bfloat16、符号/宽度） | ✅ 报错 | ❌ `klr_fold_cast` 只在范围内折叠，越界静默保留 |
| 二元 add/sub/mul 常量溢出、div/mod 溢出（INT64_MIN/-1）、移位负数/越界诊断 | ✅ 报错 | ❌ `klr_fold_binary` 折不了就保留，无诊断 |
| 算术/比较/一元折叠 | ✅ | ✅ `fold.c` 已覆盖 |
| str 比较、类对象 EQ/NE 比较 | ✅ `do_fold` | ❌ |
| `!(a<b)` 比较取反（`invert_cmp`）、LAND/LOR 常量短路 | ✅ `do_fold` | ❌（LNOT 仅常量取反） |
| 不可变全局常量传播（`OP_GLOBAL_GET/SET`、`do_propagate`） | ✅ | ❌ |
| `range(10).end` 等字段折叠（`do_const_range_fold`） | ✅ | ❌ |
| 常量 tuple 折叠 | ✅ `do_const_tuple_fold` | ⚠️ 仅常量下标读（`klr_fold_seq_get`） |
| nil unwrap 特判（`is_nil_unwrap`/`replace_uses_except_nil_unwrap`） | ✅ | ❌（isel 有绕行，见下） |

</details>

<details>
<summary><b>3️⃣ 影响范围</b></summary>

- 同一源码 `-O1`/`-O2` 行为不一致：错误代码在 `-O2` 下编译通过，问题推迟到运行时（或按运行时语义 wrap，永不出错）。
- `src/parser/backend/isel.c` 的 unwrap cast 绕行：一期后复评结论为**保留**（nil-unwrap cast 被 const_copy_prop 刻意保留，SSA 重命名仍会喂符号），注释根因已更正。
- SSA 管线 unroll（`unroll_ssa.c`）的 peel + re-fold 走 `sccp_gvn_fixpoint`，新暴露的常量同样享受不到完整折叠规则（二期覆盖）。

**「再折叠」与两套 unroll / 共用 inline 的边界**（2026-12-26 澄清）：

| 变换 | 实现 | 传统 opt（`--opt`，`-O1`） | SSA（`--ssa`，`-O2`） |
|---|---|---|---|
| inline | `inline.c` 的 `kl_inline` | ✅ 共用（`koalac.c:644`，先于两条管线） | ✅ 共用 |
| 递归自内联 rsi | `kl_recursive_self_inline` | ✅ 仅此管线（需 `--opt`） | ❌ |
| unroll | 各自独立实现 | `unroll.c` 的 `kl_unroll`（仅 `!ssa_enabled()` 时跑，`koalac.c:664`） | `unroll_ssa.c` 的 `kl_unroll_ssa`（`kl_ssa_opt` 内部） |

- **「再折叠」只指 SSA unroll**：`kl_unroll_ssa` 在第一轮 SCCP/GVN **之后**运行，剥离副本里的循环计数才变成常量（如 `for i in range(3)` 的 `10/(i-1)` → `10/-1`、`10/0`、`10/1`），要靠 unroll 后的第二轮 `sccp_gvn_fixpoint`（`opt.c:237`）折叠。
- **inline 不存在「再折叠」**：`kl_inline` 在两条管线开始之前就跑完，内联带来的常量（如 `div(10,0)` → `10/0`）第一轮 SCCP / 首个 `const_copy_prop` 就能看到。原措辞「unroll/inline 后的再折叠」把「再折叠时机」与「INLINED 诊断豁免」混在一句，就此拆开。
- **INLINED 诊断豁免是另一条约束**：内联体（`inline.c:343/609`）与 SSA unroll 副本（`unroll_ssa.c:634/646`）都带 `KLR_INSN_FLAGS_INLINED`，只折叠、不报编译错误，失败留给运行时，与传统 opt `--opt --unroll`/`--inline` 行为一致（2026-12-26 实测两侧均静默）。
- 传统 opt 的 `unroll.c`（`unroll.c:580` 同样标 INLINED）与 rsi **不在本单范围，二期不碰**。

</details>

<details>
<summary><b>4️⃣ 重开（2026-12-26）：浮点二元折叠迁移缺口，koala/math -O2 编译崩溃</b></summary>

`wombat build koala`（workspace options `-O2`）扫到 math 包：koalac 被 signal 6 中止，
`isel.c:395 isel_lower_binary: Assertion 'insn->flags & 16' failed`。触发源：

```koala
pub let INF = 1.0 / 0.0   // libs/koala/math/math.kl:25
pub let NAN = 0.0 / 0.0   // :28
```

最小复现：`pub let INF = 1.0 / 0.0` 存单文件，`koala -c -O2` 即崩；`--no-inline` 仍崩
（与 gh-164 的 inline 交互缺口**独立**）。

机制：`__init__` 里 `div 1.0, 0.0` 喂 `global_set @INF`。-O1 的宏生成折叠器
（`DEFINE_FOLD_BINARY_FUNC(div, /)`）浮点分支无零守卫，按 IEEE 折出 `inf`/`-nan`，
global_set 改用常量后 div 死代码被 DCE 删除；-O2 的 `klr_fold_binary`
（`sccp_fold.c:333/337`）`if (y == 0.0) return NULL` 拒折，div 带双常量活到 isel，
而 isel 不变量「双常量二元必带 INLINED」被打破 → ASSERT。浮点除零诊断两侧都不报
（IEEE 有定义，本不该报），缺口纯在折叠。

浮点二元折叠差异全清单（SCCP vs const_copy_prop）：

| 形态 | -O1 const_copy_prop | -O2 sccp_fold.c |
|---|---|---|
| `x / 0.0` | IEEE 折 ±Inf/NaN（无守卫） | `:333` 拒折 → isel 断言 |
| `x % 0.0` | 折 NaN（无守卫） | `:337` 拒折 → 同型隐患 |
| `x % y` 负结果 | `fmod` 后 `if (res<0) res+=y`（Python 风格，同前端 parser_expr.c:4507） | 纯 `fmod`（C 风格） |

第三行牵出预存语义分裂：运行时 trait natives（floatobj.c:220）与 JIT（jit.c:1148）
都是纯 fmod——-O1/前端折叠与运行时本就不一致，SCCP 反而与运行时一致。
常量 `-5.0 % 3.0`：-O1 折 1.0，-O2 折 -2.0。对齐方向待拍板。

对照测试缺口：`test_ssa_fold_parity.kl` 只覆盖 str 比较/range 字段/比较取反/全局传播，
无浮点 div/mod 用例，故二期收尾全绿未发现本缺口。

</details>

---

### 修复方案

<details>
<summary><b>🛠 一期：SSA 构建前补跑 const_copy_prop（消除语义差异，改动小）</b></summary>

1. `opt.c` 的 `kl_ssa_opt`：预处理 pm 在 `normalize` 之前加 `const_copy_prop_pass`（与 `kl_optimize` 首 pass 同序；此时尚未 `kl_do_ssa`，仍是非 SSA IR，pass 的前提成立）。
2. 预处理 `run_pipeline` 之后检查 `m->errors > 0` 即返回，不再进 SSA。
3. 现状退出 SSA 后复用同一 pm 会再跑一遍 `const_copy_prop`：拆成两个 pm——预处理 pm 含 `const_copy_prop`，exit pm 不含——避免重复诊断与无谓开销。
4. 复评 `isel.c:1044` 绕行：**保留，仅更新注释**（2026-12-26 实验坐实：删除后 `test_optional_func_call.kl` 的 `-O2` RUN 在 isel ASSERT 崩溃——`const_copy_prop` 经 `replace_uses_except_nil_unwrap` 刻意保留 nil-unwrap cast，cast 活到 SSA 后重命名仍会把函数/类符号喂进操作数，与是否补跑 const_copy_prop 无关；旧注释「ssa pipeline runs no const_copy_prop fold」根因表述已更正）。
5. 测试：
   - 报错对照：`test/test-kl/` 现有 `--opt` 报错测试（如 `test_const_int_cast_failed.kl`）补 `--ssa` RUN（`// RUN: koalac %s --ssa 2>&1 | filecheck %s`），div0/cast 溢出/移位越界两侧报错一致；
   - 折叠对照：新增 `-O1`/`-O2` 双 RUN 用例（`"a"=="a"`、`range(10).end`、`!(a<b)`、全局常量传播）。

</details>

<details>
<summary><b>🧩 二期：fold.c 改名 sccp_fold.c 原地扩展，-O1 脱钩（2026-12-26 修订）</b></summary>

**原则**（2026-12-26 再修订）：`fold.c` 现主要供 SCCP 使用（`const_copy_prop.c`
只用 `klr_fold_range_field`/`klr_fold_seq_get` 两个查表函数），将其改名为
`src/parser/opt/sccp_fold.c` + `include/parser/sccp_fold.h` 原地扩展，仅供 SCCP。
`const_copy_prop.c` 与之脱钩：两个查表逻辑写回 `do_const_range_fold`/
`do_const_tuple_fold` 原函数体（沿用原命名，不新增函数），删 `#include "fold.h"`，
`-O1` 行为不变。gh-159（d5a3f835）「两路径共享查表函数」的决定就此撤销：
`-O1`/`-O2` 各自维护规则，以双 RUN 对照测试锁一致性。
首版「共享 fold.c」方案已全部回退。

1. `sccp_fold.c` 覆盖 `const_copy_prop.c` 的全部能力：
   - 诊断：除零；int/uint/float/bf16 常量 cast 溢出与精度损失；移位负数/越界；
     add/sub/mul/div/mod 常量溢出（Go 规则，含 `INT64_MIN/-1`）——**SSA 里也报错**
     （用户拍板）；nil 强解包警告。
   - 折叠：算术/比较/一元（溢出报错不折）、str/bool/nil 比较、类符号 EQ/NE、
     完整常量 cast（int↔float、any 装箱、同类型解包）、`range(...).start/end/step`、
     常量 tuple 下标。
   - 逻辑：双重 lnot、`!(a<b)` → `a>=b`（float 除外）、LAND/LOR 短路、select。
   - 数据：不可变全局记录（`global_set`）与传播（`global_get`）。
2. `sccp.c` 接入：`eval_insn` 调用新规则；分析不动点后、重写前跑一遍诊断
   （只查可达块、只认最终 CONST 格值）；带 `KLR_INSN_FLAGS_INLINED` 的指令
   （共用 inline 的内联体与 SSA unroll 副本）豁免报错、留给运行时；
   重写阶段加逻辑 peephole。
3. 回退一期代码（cc47aa2a，对照测试保留）：
   - `opt.c`：`pre_pm` 去掉 `const_copy_prop` 与一期注释块；`pre_pm`/`post_pm`
     合并回单个 pm（`ssa_opt_pass`：normalize + CFG 清理 + DCE，SSA 前后复用，
     即一期前的结构）；SSA 构建前的 `m->errors` 短路删除，改挂
     `sccp_gvn_fixpoint` 之后，unroll 后的 fixpoint 再查一次（二期新增）。
   - `isel.c:1041` 注释：一期措辞「const_copy_prop keeps nil-unwrap casts
     intact」改指 SCCP 的 nil-unwrap 保留（绕行代码本身保留，不删除）。
   - `args.c` 驱动 `-O2` 帮助文本：去掉「const/copy prop, then SSA + …」措辞
     （该文件另有未提交的其他工作改动，只动这一句）。
   - `test-ir` dump 锚点：`test_ssa.kl`/`test_licm.kl`/`test_gvn.kl` 一期为
     「SSA 前 const-copy-prop」调过的 CHECK（`add %x`→`add %0`、
     `cmplt 0,%n`→`cmpgt %n,0`、move 消失等）——「After ssa」段可对照
     `cc47aa2a^` 恢复原锚点，gvn/licm 段按新管线实测重调。
   - **保留不回退**：`test-kl` 9 个 `--ssa` 双 RUN 与 `test_ssa_fold_parity.kl`
     （一致性锁，新实现下必须全过，仅头注释措辞随二期更新）；
     `Koala_Design_Overview.md` 的 rsi 措辞、`args.c` 的 `--debug`/`--test`
     帮助调整、`koalac.c` 帮助行序（均与本单管线无关，一期顺带改动）。
4. 测试：
   - 一期双 RUN 报错/折叠对照用例必须全过；
   - `test-run/test_sccp.kl` 的 `wraps()`（期望 `INT64_MAX+1` 回绕）与
     「SSA 报溢出」冲突，改为运行时才确定的值（用户已确认）；
   - 新增：内联除零豁免、unroll 克隆折叠不报错、死分支 `1/0` `-O2` 不报
     （与 `-O1` 的已记录差异）。
5. 验收：SSA unroll（`unroll_ssa.c`）后的第二轮 `sccp_gvn_fixpoint` 对新暴露
   常量正常折叠（副本 INLINED 只折叠不报错）；
   `./test-debug.sh`、`./test-asan.sh`、`./test-release.sh` 全绿。

</details>

<details>
<summary><b>🔧 三期：浮点二元折叠对齐（2026-12-26 重开，待授权）</b></summary>

原则沿用二期：SCCP 实现与 const_copy_prop 一致（用户裁定），双 RUN 对照锁一致性。

1. `sccp_fold.c` 浮点分支：DIV/MOD 去掉 `y == 0.0` 守卫，按 IEEE 折叠
   （`klr_const_float` 可表示 inf/nan，-O1 dump 已证实）；「as the run time
   computes it」注释随语义决策同步。
2. 浮点 `%` 负结果：是否加 `if (res < 0) res += y` 取决于语义拍板——
   对齐 -O1/前端（Python 风格）或维持运行时/JIT（纯 fmod）；若选后者，
   -O1/前端的调整才是偏差，另行记录。
3. 测试：`test_ssa_fold_parity.kl` 补浮点 div0/mod0/负 mod 双 RUN；
   math INF/NAN 形态（`pub let INF = 1.0 / 0.0` + 使用点）-O2 运行回归。
4. 验收：math 包 -O2 编译通过；koala 全 workspace -O2 扫描续跑；
   debug/asan/release 三配置全量回归。

</details>

<details>
<summary><b>⚠️ 风险与边界</b></summary>

- 二期后 SSA 管线不再挂 `const_copy_prop`；`-O1` 的 `kl_optimize` 管线不受影响。
- SCCP 报错只认可达块的最终 CONST 格值：乐观 CONST 可能还会降到 BOTTOM，
  诊断必须放在分析不动点之后；TOP/BOTTOM 一律不当常量报错。
- 同一 insn 二次报错：诊断只在重写前跑一遍，且尊重 `insn->error` 已置位。
- 可达性差异：`-O1` 的 `const_copy_prop` 遍历所有块（含随后被 CFG 清理删掉的
  死块），SSA 只诊断可达代码——死块里的常量错误 `-O2` 不报，记录为已知差异。
- INLINED 诊断豁免：共用 inline（`inline.c`，先于两条管线）的内联体与 SSA unroll
  （`unroll_ssa.c`）副本都带该标记，新暴露常量正常折叠、但不报编译错误，
  与传统 opt `--opt --inline`/`--opt --unroll`（`unroll.c`）行为一致；
  传统 opt 的 `unroll.c` 与 rsi 不在本单范围。
- 两套规则实现（`const_copy_prop.c` 与 `sccp_fold.c`）靠双 RUN 对照测试锁一致性。

</details>

<details>
<summary><b>✅ 验收清单</b></summary>

一期：

- [x] `kl_ssa_opt` 预处理加 `const_copy_prop` + errors 短路 + pm 拆分
- [x] 报错对照测试（`--opt`/`--ssa` 双 RUN：div0、cast 溢出、移位越界）
- [x] 折叠对照测试（str==、range.end、`!(a<b)`、全局常量传播）
- [x] `isel.c:1044` 绕行复评（删除或更新注释）

二期：

- [x] `const_copy_prop.c` 脱钩：查表逻辑写回 `do_const_range_fold`/`do_const_tuple_fold` 原函数体，删 `fold.h` 引用
- [x] `fold.c`/`fold.h` 改名 `sccp_fold.c`/`sccp_fold.h` 并原地扩展：cast/溢出/移位/除零诊断 + str·bool·类符号比较、取反、LAND/LOR、range/tuple、全局传播
- [x] SCCP 诊断接入（可达才报错 + INLINED 豁免 + 最终格值）
- [x] 回退一期管线代码：`opt.c` 去 SSA 前 `const_copy_prop` + pm 合并 + errors 短路后移；`isel.c` 注释、`args.c` `-O2` 帮助文本同步
- [x] `test_sccp.kl` `wraps()` 调整为运行时值；新增内联/unroll/死分支诊断豁免用例（`test-kl/test_inline_const_div0_exempt.kl`、`test_unroll_const_div0_exempt.kl`、`test_dead_branch_div0_diverge.kl`，2026-12-26 用户授权后新增，三配置全过）
- [x] SSA unroll（`unroll_ssa.c`）后再折叠验证：剥离常量能折（`10/-1` → `-10`），副本 `10/0` 不报错留运行时；`--ssa --unroll` 与 `--opt --unroll` 双 RUN 对照

收尾：

- [x] 二期后 `./test-debug.sh`、`./test-asan.sh`、`./test-release.sh` 全量回归全绿（debug lit 756/758 + C 18/18；asan lit 756/758 + C 17/17 无内存错误；release lit 756/758 + C 18/18；三配置唯一失败均为 `test_readline_exit_seq.kl` 预存 flaky，已立 gh-165，非本单引入）
- [x] `docs/koala_ssa_opt.md` 管线/诊断说明按二期同步（管线图、SCCP 诊断/折叠、const_copy_prop 脱钩、死分支差异）

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [gh-161](issue-gh-161.md)（已修复）：phi coalescing CFG 干涉，同属 SSA 质量线；其 CLI 配套把驱动 `--ssa` 退役为 `-O2`，本单复现命令中 `--ssa` 均指 `koalac` 编译器开关。
- [gh-163](issue-gh-163.md)：de-ssa PHASE B 把 optional 使用点重命名为非 optional local（-O2 库级 46 败的统一根因）；出错在 de-ssa 阶段，与本单一期（SSA 前 const_copy_prop）无关。
- [gh-164](issue-gh-164.md)：同一 isel.c:395 断言的 inline 交互触发（窄化整型）；本单三期的浮点除零触发与其独立（`--no-inline` 仍崩），math INF/NAN 崩溃归本单。
- `docs/koala_ssa_opt.md` §6 #2（SSA 内 copy prop / 冗余 phi 删除）相邻但独立。
- 与存量 [issue-160](../issue-160.md)（gh-123，JIT frame clear）无关，仅编号撞车。

</details>