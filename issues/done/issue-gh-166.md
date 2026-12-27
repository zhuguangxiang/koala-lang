# gh-166. 严格对齐 const_copy_prop，所有功能都对齐（含 gh-160/gh-164）

← 返回 [问题列表](../issues.summary.md)

- [x] 1. **float div0/mod0 IEEE 折叠**：去掉 `sccp_fold.c:333/337` 的 `y == 0.0` 拒折守卫，按 IEEE 折出 inf/nan（`-O1` 宏生成折叠器本就如此）；消除 `-O2` 编译 `koala/math` 的 `isel.c:395` 崩溃；对拍补 float div0/mod0 用例 + math `INF/NAN` 形状 `-O2` 回归（原 gh-160 三期）（✅ 2026-12-26：对拍 4 例双 RUN + test_float_inf_nan.kl O1/O2 + 最小复现 -O2/--no-inline + math 包 -O2 2 tests + test-debug 761 lit/18 ctest 全绿）
- [x] 2. **float `%` 负数结果对齐**：SCCP 补 `if (res < 0.0) res += y` Python 式调整，与 `-O1`/前端（`parser_expr.c:4507`）一致（方向 A，按「严格对齐 const_copy_prop」指令）；编译期 vs 运行时（`floatobj.c:220`/`jit.c:1148` 纯 fmod）的既有分裂另行记录；对拍补 `-5.0 % 3.0` 等用例（原 gh-160 三期）（✅ 2026-12-26：对拍 3 例双 RUN（1.0/2.0/-5.0）+ test_sccp.kl float_mod 期望 -1→2（该 -O2 测试原锁定旧 SCCP 行为，-O1 实测输出 2）+ test-debug 761 lit/18 ctest 全绿；运行时分裂实证：解释器 `_float_mod` 与 JIT `emit_float_mod` 均纯 fmod，归 gh-168）
- [x] 3. **函数 unwrap cast 折叠**：`f!`（f 为函数值，永不为 nil）的 unwrap 折叠，对齐 `const_copy_prop.c:1432-1441` 的 `klr_is_func/klr_is_extfunc` 分支；对拍用例（✅ 2026-12-27：折叠点落在 de-ssa 清理 pass `ssa_copy_prop.c` 而非 SCCP——phi coalescing 才把函数符号喂进 cast，SCCP 阶段操作数仍是 let local；新增 `fold_func_unwrap`（func/extfunc + proto 精确相等才折）；新增 `test-ir/test_ssa_func_unwrap.kl` 双 RUN 对拍、`test-run/test_func_unwrap_o2.kl` 与 `test_func_unwrap_nil.kl` 三 RUN（O1 / O2 / O2-no-jit），`test_opt_func_bang_call.kl` 补 `-O2` RUN；全量 debug 766 lit / 18 ctest 全绿）
- [x] 4. **内联后窄化整型双常量折叠**（原 gh-164 项 A）：查清 SSA 侧机制（O1 有 `is_number_type_change` move 守卫，SSA phi 路径无等价物），修复 `isel.c:395 ASSERT(INLINED)`；为 `test_number_move_no_prop.kl` / `test_number_narrow_values.kl` 启用 `-O2` RUN（2026-12-27 用户裁定**拆出至 [gh-173](../issue-gh-173.md) 独立跟踪**，转出本单范围；缺陷未修、机制已查清见下方「项 4 调查记录」，两用例仍 UNSUPPORTED 由 gh-173 跟踪）
- [x] 5. **恒等 `cast T to T` 消除**（原 gh-164 项 B）：trait/class 单例 self 的恒等 cast 在 SCCP/de-ssa 消除或 isel 正确 lower，修复 `isel.c:1181 ASSERT(0)`；为 `test_class_to_trait.kl` 启用 `-O2` RUN（✅ 2026-12-27：`ssa_copy_prop.c` 新增 `fold_identity_cast`，见下方「项 5 实施记录」；test_class_to_trait 启用 O2/O2-no-jit 双 RUN + 新增 `test-ir/test_ssa_identity_cast.kl` 双 RUN 对拍 + `test-run/test_identity_cast_nil.kl` 三 RUN nil panic 用例；test-debug 771 发现 / 768 lit / 3 unsupported / 18 ctest 全绿）
- [x] 6. **死分支诊断口径对齐**（方向 A，与 gh-170 一并拍板）：O1 对死块也报常量错误/nil unwrap 告警，SCCP 原只报可达块；`sccp.c` 新增 `sccp_diagnose_dead_blocks`——分析后用**影子 SCCPContext** 拷贝可达格子、把全部 phi 置 BOTTOM、仅对死块按布局序求值到局部不动点再调 `klr_sccp_diagnose`，真实 ctx/rewrite 不动（✅ 2026-12-27：`test_dead_branch_div0_diverge.kl` 重写并改名 `test_dead_branch_div0_parity.kl` 双 RUN 对齐 + 新增 const/shift/nonconst/dead_loop/inline_exempt/nil_guard_warn 共 6 例；修掉 `range(0)` 死循环 phi 误报；test-debug 777 发现/774 lit/3 unsupported/18 ctest 全绿，valgrind 0 泄漏，见下方「项 6 实施记录」）
- [x] 7. **-g 调试 let 名字保留验证**（✅ 2026-12-27 验证完成，用户定案：**`-g` 只给传统 opt 管线（O1）使用，O2/SSA 不支持 -g**，不补 SSA 侧守卫）：实证 `-g --ssa` 丢名两条路径——SCCP 常量重写 RAUW 命名 let、SSA 重命名后只写 var（含单赋值）被 DCE 删除；`ssa_copy_prop.c:108` 守卫只保住非常量 let 拷贝；终端用户已被 `koala --debug` 屏蔽 -O2（warning 回落 --opt），见下方「项 7 验证记录」
- [x] 8. **机制差异抽查**：ret 转发、var 拷贝传播、OP_IR_LOCAL/MAKE_INTF/UPCAST_INTF let 转发在 SSA 下的等价性抽查（预期等价，逐项对拍确认）；var 函数值一项已实证**强度不等价**（-O1 要求 local immutable，-O2 只看单定义），归 [gh-171](issue-gh-171.md)（2026-12-27 已定方向 A·SSA 更强·不修·归档）；其余机制 9 探针双管线对拍**语义全等价**（2026-12-27 验证完成·无代码改动，见下方「项 8 验证记录」）
- [x] 9. **全量验证**：对拍套件扩齐后 debug/asan/release 全量回归绿；最小复现 `pub let INF = 1.0/0.0` 在 `-O2` 编译通过；`koala/math` `-O2` 构建通过（✅ 2026-12-27：三套 clean 全量回归各 777 发现/774 lit/3 unsupported/0 失败，ctest 18/18/17，ASan 0 sanitizer 报告；`libs/koala` `-O2` force 编译 30/30 包无错；最小复现 INF/NAN `-O2`/`-O1` 均 RC=0，见下方「项 9 验证记录」）
- [x] 10. **收尾**：恢复 `libs/koala/__ws__.toml`（备份 `/tmp/koala_ws_orig.toml`，是否保留 `-O2` 届时定）；处置 `libs/std` `-O2`/builtin `--ssa` 未安装改动；恢复 19 包 `-O2` 扫描（json kldb logging math random re readline redis shlex socket sse sqlite3 tarfile time tls toml uuid wombat zipfile zlib），遇错即停（✅ 2026-12-27：ws 已还原 `-O`；libs git 干净，std=`-O`、builtin=`--ssa` 均为已提交默认无待处置改动；19 包已被 30 包 `-O2` 台账覆盖全过无需重扫；用户裁定**刷回 -O 并重装**——工作区 `wombat build --force` 重建 std/koala 全 `-O` + install，源码 dist 与已安装产物 md5 一致，编译器同步安装，见下方「项 10 收尾记录」）

### 详细描述

---

<details>
<summary>📋 立项背景与范围</summary>

用户指令（2026-12-26）：**严格对齐 const_copy_prop，所有功能都对齐**，把 gh-160 和 gh-164 包含进去，列出现在所有差异，一个个实现。

本单为伞形单（umbrella）：[gh-160](issue-gh-160.md)（SCCP 语义对齐，一二期已完成、三期未做）与
[gh-164](issue-gh-164.md)（-O2 isel 崩溃两项）全部剩余项并入本单，两单关闭（superseded，非修复完成）。
对齐基准：`-O1` 的 `src/klr/opt/const_copy_prop.c`（1584 行）；对齐对象：`-O2` 的
`src/klr/ssa/sccp_fold.c`（749 行）+ `src/klr/ssa/sccp.c`（1201 行，eval_insn 分派 + rewrite）。

</details>

---

<details>
<summary>🔍 审计方法（2026-12-26）</summary>

通读两侧全部折叠/传播/诊断代码逐能力对照：const_copy_prop.c 全文（cast 检查三函数、
宏生成算术折叠、比较六 op、LAND/LOR/LNOT/select、nil unwrap、global 传播、move 拷贝传播、
range/tuple 折叠、-g 守卫），sccp_fold.c 全文（klr_fold_binary/unary/cast/seq_get/range_field、
cast 检查、诊断），sccp.c eval_insn（phi/binary/类符号/LAND-LOR/unary/select/cast/seq_get/
range/global_get）与 rewrite（invert_cmp/fold_lnot/nil unwrap 保留）。关键疑点用最小 kl
双路径 dump 实证（uint 变号 cast、float div0/mod0、float % 负数）。

</details>

---

<details>
<summary>📊 确认差异清单（7 项，逐项实现）</summary>

| # | 差异 | -O1（基准） | -O2（现状） | 证据 |
|---|------|------------|------------|------|
| 1 | float div0/mod0 | 宏生成折叠器无零守卫，按 IEEE 折出 inf/nan | `sccp_fold.c:333/337` `y==0.0 return NULL` 拒折 → 双常量 div 存活到 isel | `koala -c -O2` 编译 `pub let INF = 1.0/0.0` 即崩 `isel.c:395 ASSERT(INLINED)`；`--no-inline` 仍崩；math.kl:25/28 触发 |
| 2 | float `%` 负数结果 | `__float_binary_mod_op` 折后 `if(res<0) res+=y`（Python 式，前端 parser_expr.c:4507 同） | `fmod(x,y)` 纯 C 语义，无调整 | `-5.0 % 3.0`：O1 折 `1.0`，O2 折 `-2.0`（双 dump 实证）；运行时 floatobj.c:220 / jit.c:1148 也是纯 fmod（既有编译期/运行时分裂，O1 同样存在） |
| 3 | 函数 unwrap cast | do_propagate OP_IR_CAST：src 为 func/extfunc 且 proto 精确相等 → 折掉 `f!`（const_copy_prop.c:1432-1441） | eval_insn OP_IR_CAST 只折 LATTICE_CONST，函数符号不是常量 → 不折 | 代码对照确认；sccp.c 无 klr_is_func 处理 |
| 4 | 内联后窄化双常量 | O1 内联路径不产生该形状（move 有 is_number_type_change 守卫 + 宏折叠器兜底） | int8/uint8 移入 int64 local 后双常量二元 op 既未折也未标 INLINED | gh-164：test_number_move_no_prop.kl / test_number_narrow_values.kl，`-O2` 崩 isel.c:395；机制待查（项 4 实施时） |
| 5 | 恒等 cast T→T | O1 管线该形状被消除/不产生 | trait/class 单例 self 的 `cast T to T` 原样到 isel klass→klass 分支 | gh-164：test_class_to_trait.kl，崩 isel.c:1181；与 gh-163 optional 守卫无关（已排除） |
| 6 | 死分支诊断 | 逐块扫描，死块中的常量除零/溢出也报错 | SCCP 只分析可达块，死块不诊断 | ✅ 已对齐（方向 A）：影子上下文死块诊断，phi 置 BOTTOM 防误报；test_dead_branch_div0_parity.kl 双 RUN 锁定（原 diverge 改名） |
| 7 | -g let 名字保留 | simple_ra_enabled() 时跳过 let 转发（done/issue-168，保调试名字表） | sccp.c/de-ssa 未见等价守卫 | 代码 grep 无 simple_ra；待实证 -O2 -g 是否丢名字 |

**方向决策（项 2）**：按用户「严格对齐 const_copy_prop」指令取方向 A——SCCP 补 Python 式调整对齐 O1/前端；
编译期 vs 运行时分裂是 O1 既有问题，不在本单扩大范围，单独记录待议。

</details>
---

<details>
<summary>✅ 已验证对齐（无需改动）</summary>

- int/uint 加减乘除模 + Go 式常量溢出诊断、常量零除数诊断（含被除数为变量）、INT64_MIN/-1；
- 移位折叠 + 负/超 63 计数诊断（lhs 非常量也诊断）；
- 六个比较 op：int/uint/float/str/bool/nil-nil/nil-mixed/类符号指针相等，两侧一致；
- unary neg/not 64 位回绕、float neg；lnot 常量折叠、双 lnot、比较取反（**float 排除 NaN 语义两侧一致**，sccp.c:1037）；
- LAND/LOR 短路（含 rhs 常量吸收，sccp.c:250-255）；select 常量条件；
- 常量 tuple 常量下标读、range start/end/step；
- cast 有效性检查 + 诊断（int/uint/float/bf16 全组合，含精度损失/负数转 uint/NaN 转 int）；
  **uint 变号 cast 已对齐**：`t[int(i)]`（i uint8）双路径均折 `ret 30`（2026-12-26 koalac --opt/--ssa 实证），gh-159 的「两路径 cast 折叠差异」注记已过时（二期重写时消除）；
- 全局常量传播（两侧同用 type_allowed_to_prop，sccp.c:331/459）；
- nil unwrap 保留 + 警告（sccp.c:680/695 与 const_copy_prop.c:549-576 等价）；
- INLINED 诊断豁免（两侧一致，设计使然）。

</details>

---

<details>
<summary>🔁 机制差异（SSA 等价机制，项 8 抽查）</summary>

O1 的 ret 操作数转发、var 基本块内拷贝传播、OP_IR_LOCAL/MAKE_INTF/UPCAST_INTF 的 let 转发，
在 SSA 下由格传播 + phi coalescing 承担，预期终态 IR 等价；项 4 的 is_number_type_change
守卫与此相关（SSA 无等价守卫可能是窄化双常量形状的成因），实施项 4 时一并查清。

</details>

---

<details>
<summary>🧪 最小复现</summary>

```koala
// /tmp/div0.kl —— 项 1，-O2 必崩（isel.c:395），-O1 正常
pub let INF = 1.0 / 0.0
```

```bash
koala -c -O2 -o /tmp/div0.klc /tmp/div0.kl          # ASSERT(INLINED) 崩溃
koala -c -O2 --no-inline -o /tmp/div0.klc /tmp/div0.kl  # 仍崩（与内联无关）
```

```koala
// 项 2：-5.0 % 3.0 → O1 折 1.0，O2 折 -2.0
func f() float64 { return -5.0 % 3.0 }
```

项 4/5 复现见 [gh-164](issue-gh-164.md)：`koala test/test-run/test_number_move_no_prop.kl ++ -O2`、
`koala test/test-run/test_number_narrow_values.kl ++ -O2`、`koala test/test-run/test_class_to_trait.kl ++ -O2`。

</details>

### 修复方案

---

<details>
<summary>🔧 实现顺序（一个个实现，每项独立验证）</summary>

按依赖与风险排序，每项：改代码 → 补对拍/回归用例 → 跑相关测试 → 全量回归 → 下一项。

1. **项 1（float div0/mod0）**：删 sccp_fold.c:333/337 零守卫，直接 `x / y`、`fmod(x, y)`；
   更新文件头「a division by zero ... fails」注释区分 int（诊断）/float（IEEE）；
   对拍补 `1.0/0.0`、`-1.0/0.0`、`0.0/0.0`、`1.0%0.0` RUN 用例；math INF/NAN 形状 -O2 回归。
   此项解锁 math 及 19 包扫描。
2. **项 2（float % 负数）**：MOD float 分支折后 `if (res < 0.0) res += y;`（与 O1 宏、前端一致）；
   对拍补 `-5.0%3.0`、`5.0%-3.0`、`-5.0%-3.0`；运行时分裂另记待议（不扩范围）。
3. **项 3（函数 unwrap）**：eval_insn OP_IR_CAST 增 func/extfunc 分支（proto 精确相等折掉），
   对齐 const_copy_prop.c:1432-1441；对拍用例。
4. **项 4（窄化双常量）**：先复现 gh-164 dump 查清 SSA 侧未折原因（疑似 move/phi 类型变化传播
   与 O1 is_number_type_change 守卫不对应），修复后为 test_number_move_no_prop.kl /
   test_number_narrow_values.kl 启用 -O2 RUN。
5. **项 5（恒等 cast）**：查清 O1 消除路径，在 SCCP/de-ssa 补恒等 cast 消除（或 isel 正确 lower），
   为 test_class_to_trait.kl 启用 -O2 RUN。
6. **项 6（死分支诊断）**：默认严格对齐——SCCP 分析后补一遍全块常量诊断扫描（复用
   klr_diagnose_insn，INLINED 豁免不变）；更新/移除 test_dead_branch_div0_diverge.kl 分歧锁定。
   若实施中发现与 SSA 哲学冲突的硬障碍，停下来向用户报告再定。
7. **项 7（-g 守卫）**：-O2 -g 实证 let 名字是否丢失；若丢，在 de-ssa/phi coalescing 补
   simple_ra_enabled() 等价保护（参照 done/issue-168 的 O1 修法）。
   （2026-12-27 用户定案：-g 只给传统 opt/O1 使用，O2 不用 -g，不补守卫，验证记录收口。）
8. **项 8（机制抽查）**：ret 转发/var 拷贝/三类 let 转发各补对拍用例确认等价。
9. **项 9/10（验证收尾）**：全量回归三套；恢复 __ws__.toml；处置 std/builtin 未安装改动；
   恢复 19 包 -O2 扫描（依赖序：time→datetime→logging；socket→tls→redis；zlib→gzip→tarfile/zipfile；
   math→json→sse；base64/crypto→uuid；readline→kldb；toml→wombat；其余独立），遇错即停记录。

</details>

---

<details>
<summary>✅ 项 3 实施记录（2026-12-27）</summary>

**折叠点与立项描述的偏差**：立项写「SCCP 补」，实测 SCCP 阶段 cast 的操作数还是 let local
（`cast %g (func)? to func`），函数符号是 `exit_ssa_func` 里 `klr_phi_coalescing_exit_ssa_pass`
之后才出现的（`ssa.c:430-448`：coalescing → `klr_ssa_copy_prop_pass` → dce → normalize）。
`type_allowed_to_prop` 对 func 类型返回 0，所以也不是 let 转发做的。因此折叠放在 de-ssa 清理
pass `ssa_copy_prop.c`，新增 `fold_func_unwrap`：`insn->error == 0` 且操作数为 func/extfunc
且 `type_spec_equal_exact(proto, insn->ts)` 才 RAUW 掉 cast（proto 不等的真转换保留）。

**形状对拍（`/tmp/probe_unwrap.kl` 实测终态 IR）**：

| 形状 | -O1 | -O2（修复后） |
|---|---|---|
| `let a IntFn? = twice; a!(2)` | `call @twice [const], 2` | 同上 ✅ |
| `let f LenFn? = len; f!("abcd")`（extfunc） | `make_intf` + `call @len [path='std/builtin']` | 逐字相同 ✅ |
| `var a IntFn? = twice; a!(3)`（单赋值） | 保留 `cast %a (func)? to func` | 折掉 → `call @twice [const], 3`（优化强度差异，[gh-171](issue-gh-171.md) 已定方向 A·不修） |
| `let a IntFn? = nil; a!(4)` | 保留 cast（isel → nil_check） | 保留 ✅ |
| `var a` 由 nil/函数合并后 `a!(5)` | 保留 cast | 保留 `cast %lc.a.phi.0` ✅ |

**新增/改动用例**：`test/test-ir/test_ssa_func_unwrap.kl`（OPT/SSA 双 RUN，覆盖上表 5 形状）、
`test/test-run/test_func_unwrap_o2.kl`（let/var/链式 let/参数 unwrap/phi 合并，O1+O2+O2-no-jit）、
`test/test-run/test_func_unwrap_nil.kl`（nil 仍 panic 的守卫，三 RUN）、
`test/test-run/test_opt_func_bang_call.kl` 补 `-O2` RUN。

**回归**：`lit` 766 通过 / `LIT_RC=0`，`ctest` 18/18 / `CTEST_RC=0`（日志 `/tmp/reg166_3.log`）。

**顺带发现（既有问题，未在本单修）**：

1. `@intrinsic` 内建（`len`/`hash`）当函数值调用会 panic：`let f LenFn = len; f("abcd")` →
   `Error: unreachable code executed`（`__builtin__.kl:98-99` 空体，只在直接调用点降级为专用指令）。
   与 unwrap/优化级别无关，`-O1`/`-O2`/no-jit/`--no-inline` 一致 → 已开 [gh-169](../issue-gh-169.md)。
2. nil 守卫后的 unwrap 告警口径不一致：`let a IntFn? = nil; if a != nil { a!(6) }` 在 `-O1`
   仍报 `forced unwrap ('!') of a nil value`，`-O2` 不报（`str?` 同样）→ 已开
   [gh-170](issue-gh-170.md)，方向须与本单项 6 一并拍板（已定方向 A 并归档）。

</details>

---

<details>
<summary>📌 项 4 调查记录（2026-12-27，已拆出至 gh-173 独立跟踪）</summary>

**结论**：机制已查清，2026-12-27 用户裁定**拆出至 [gh-173](../issue-gh-173.md) 独立跟踪**
（修复方案待定），本单不再跟踪此项，以下调查记录移交 gh-173。两个新增用例
`test/test-run/test_number_narrow_boundary.kl`、`test/test-ir/test_ssa_number_narrow.kl`
置 `UNSUPPORTED: true`（缺陷基线不能算 pass），修复后删该行恢复回归。

**崩溃机制（双路径 dump 实证）**：
- 触发条件是 **uint/int 混种**，不是位宽窄化：同号窄化（int8→int64）与 float 混宽
  SCCP 照折，掩盖同一非法 IR；混种对 SCCP 拒折（sccp_fold.c:320-324），双常量
  无 INLINED 存活到 isel 撞 `isel.c:395 ASSERT(INLINED)`。
- **var 路径**：`build_ssa`（ssa.c Phase 1）对非 CONST 标记 local 的单定义替换
  不做类型检查，`move %w int64, 5 uint8` 的边界被抹掉 → `add 5 uint8, 1 int64`。
- **let 路径（新发现，推翻此前「let 不崩」结论）**：`let w int64 = uint8(5)` 同样崩。
  build_ssa 阶段 let 还在（`move %w int64, %0 uint8`），**SCCP 的 let 求值/替换**把
  `5 uint8` 原样代入 int64 运算，de-ssa 后同为 `add 5 uint8, 1 int64`。此前 let+int8
  不崩只因同号对被折叠。修复须同时覆盖这两条路径。
- 内联只是第二来源（`pass_int64(uint8(5)) == 5`）；`var` 形状无内联也崩。

**根源在 irgen（`--opt --dump=no-opt-ir` 实证）**：隐式数值宽化多数场景不生成 cast：
let/var 初始化与再赋值、实参、`global_set`、`set_field`、`seq.set`、列表字面量元素、
`ret` 到 `T?`（int8→int64? 直接 `ret %a int8`）均无 cast；仅 `return` 到非 optional
宽类型有 cast。O1 靠 `is_number_type_change` 守卫（const_copy_prop.c:1155/1232）让
混种不上运算指令，VM 按操作码类型宽松取值兜住，并非真正处理了混种。

**已确认的语义边界（用户拍板）**：
- `move` 是唯一允许 optional→T 的指令，optional 的基础类型也要与 T 兼容；
- `var x int64? = a`（int8→int64?）**不需要** cast，move 本身承担包装/宽化；
- 非 optional 目标（int64 ← uint8）是否必须 cast **待定**——这正是崩溃形状，
  方案（irgen 补 cast / 传播处转换 / 其他）由用户定夺后再落地。

**isel 的 INLINED 机制**：双常量本身合法（内联/展开克隆指令带 INLINED，溢出/除零
留运行时，isel.c:394-399 把左常量装入寄存器兜底），问题仅在**两侧类型不一致**；
给 SSA 产物补打 INLINED 不可取（类型仍错，可能静默算错）。

**O1 现象对照（let+uint8 最小复现）**：O1 输出 `6 <class 'int64'>`，IR 保留
`move %w int64, 5 uint8` + `add %w int64, 1 int64`，字节码
`load_uint_imm r0,#5; int.add_imm r0,r0,#1`——isel 按 local 声明类型选指令。

</details>
---

<details>
<summary>✅ 项 5 实施记录（2026-12-27）</summary>

**机制与立项描述的偏差**：立项写「trait/class 单例 self 的恒等 cast」，实测触发形状是
**optional 局部变量重赋值后的 unwrap**：`var o Animal? = nil; o = Cat(); o!.name()`。
SSA 版本化后 unwrap cast 的操作数被重命名为 `make_intf` 值（类型已是 `Animal`，非
optional），`cast Animal? to Animal` 退化为 `cast Animal to Animal`；isel 的
klass→klass 分支断言 `trait(src) && klass(dst)`（isel.c:1181）失败。O1 不跨 optional
边界转发，从不产生该形状（`test_class_to_trait.kl` 的 O1 IR 无任何 Animal→Animal cast）。

**修法**：按项 3 先例折在 de-ssa 清理 pass `ssa_copy_prop.c`，新增 `fold_identity_cast`：
`insn->error == 0` 且 `type_spec_equal_exact(src->ts, insn->ts)` 时 RAUW 掉 cast；
**泛型 type var 除外**（擦除体的 return 路径仍需 isel 降级 OP_DYNAMIC_CAST 解析 itable）。
分派顺序：先 `fold_func_unwrap` 再 `fold_identity_cast`。isel 断言不动，继续当非法形状
的哨兵。

**形状对拍（`test-ir/test_ssa_identity_cast.kl`，双 RUN）**：

| 形状 | -O1 | -O2（修复后） |
|---|---|---|
| `var o Animal? = nil; o = Cat(); o!.name()` | 保留 `cast %o Animal? to Animal` | 恒等 cast 折掉，`call @Animal:name, %make_intf` ✅ |
| 分支合并后 `o!.name()`（phi） | 保留 cast | 保留 `cast %lc.o.phi.0 Animal? to Animal`（nil_check）✅ |

**回归**：`test_class_to_trait.kl` 启用 `-O2` 与 `env KOALA_JIT=0 … -O2` 两条 RUN，
17 行输出全对；`./test-debug.sh` 全量：lit **770 发现 / 767 通过 / 3 unsupported / 0 失败**
（unsupported = 项 4 两例 + issue-136 一例），ctest 18/18（日志 `/tmp/reg166_5.log`）。

**Review 后续（同日）**：

- 文件头注释纠正：恒等 cast SCCP **看得到但不折**（操作数非格常量），只有函数 unwrap
  是 phi 合并在 SCCP 之后才产生的形状。
- `type_spec_equal_exact` 的 switch 缺 `TYPE_UNRESOLVED` / `TYPE_PACKAGE` /
  `TYPE_MANGLED` 三种（default 走 `UNREACHABLE`），`fold_identity_cast` 对这三种
  src 类型先行跳过，避免极端形状触发断言。
  **2026-12-27 复审改为 ASSERT**：unresolved/mangled 在 irgen 前已解析、package
  不承载值类型，正常流水线不可达，静默跳过会掩盖前端 bug；守卫改为
  `ASSERT(kind 非此三种)`，真触发时明确报错。复验：全量 lit 780/777/3 unsupported/
  0 失败，std+koala 两库 -O 与 -O2 force 重建均 RC=0 无断言触发。
- `fixedslot` / `slotindex` 核实：只在 isel 阶段赋值（本 pass 之后），de-ssa 删 cast
  时不存在可丢失的槽位信息，无需仿照 isel 函数符号路径复制。
- 补运行用例 `test-run/test_identity_cast_nil.kl`（三 RUN）：分支合并的 optional 为
  nil 时 O1/O2 均按预期 panic（`forced unwrap (!) of a nil value`），非 nil 重赋值
  unwrap 正常调用。
- 项 4 两用例补文件末尾换行、修正 `s1_let_int` 过时注释（-O2 会折掉 let 局部）。
- 复跑全量：lit **771 发现 / 768 通过 / 3 unsupported / 0 失败**，ctest 18/18
  （日志 `/tmp/reg166_review.log`）。

</details>
---

<details>
<summary>✅ 项 6 实施记录（2026-12-27，方向 A）</summary>

**方向拍板**：与 [gh-170](issue-gh-170.md) 一并取**方向 A**（对齐 -O1，死块也报）。
理由：默认构建是 -O1，代码合法性不应随优化强度变化；只动 `sccp.c`，不必给 -O1 基准
加可达性分析。代价：gh-170 的守卫噪声告警也搬到 -O2（仅告警，不阻断）。

**机制**：`sccp_gvn_fixpoint`（opt.c:136）每轮 `kl_do_sccp` = 分析 → **诊断** → rewrite，
死块只在 `sccp_rewrite` 才删除，诊断时仍在。`sccp_diagnose`（sccp.c:661）原只走
`bb->visited`。新增 `is_dead_block`（跳过 visited、跳过 `fn->sbb`/`fn->ebb` 哨兵）+
`sccp_diagnose_dead_blocks`：在 `sccp_diagnose` 之后调用，建一个**影子 SCCPContext**，
用 `hashmap_iter_*` + `mm_alloc_obj` + `hashmap_put_only` 拷贝可达格子，仅对死块按布局序
求值到局部不动点（手动处理 OP_MOVE，跳过 phi/终结指令，**不** `record_global_set`，
避免死代码常量跨函数泄漏），再调 `klr_sccp_diagnose`。真实 ctx 与 rewrite 完全不动。
为 hashmap 比较器补前向声明 `static int __lattice_equal__(void*, void*);`（定义在 ~1116 行）。

**phi 误报修复（关键）**：循环头 bb1 可达，phi `%i.phi.0 = phi 0, %backedge` 因回边前驱
死掉而折成常量 0；死循环体 `1/i` 继承该 0 → 误报 div0。但该 0 只对可达前驱成立，对死路径
不成立。修法：影子格子播种后把**全部 phi 强制置 BOTTOM**（`set_lattice` meet 到 BOTTOM），
与 -O1 无 phi、不折循环/合并值的能力一致。实证 `for i in range(0) { 1/i }` 修后 O1/O2 均无错；
真实运行的循环（`range(3)`）两侧也都不报（循环变量非常量，div0 留运行时）。
单赋值 var 常量两侧本就都传播（`var x=0; 1/x` O1/O2 均报），无新误报。

**新增/改动用例**：
- `test/test-kl/test_dead_branch_div0_diverge.kl` → 重写并改名 `test_dead_branch_div0_parity.kl`，
  两条 RUN（--opt/--ssa）都 FileCheck 同一 div0 错误（原锁定分歧，现锁定对齐）；
- `test_dead_branch_const_parity.kl`：死块 let 链派生 div0 + 溢出 + 坏 cast，双 RUN；
- `test_dead_branch_shift_parity.kl`：死块超范围移位（前端报错，koalac 退出非零，RUN 带 `!`）；
- `test_dead_branch_nonconst.kl`：死块非常量除数，双 RUN 均编译通过（负例）；
- `test_dead_loop_nonconst.kl`：`range(0)` 死循环 phi 误报回归（双 RUN 编译通过）；
- `test_dead_branch_inline_exempt.kl`：死块内联克隆 `f(0)` 保留 INLINED 豁免（双 RUN 编译通过）；
- `test/test-run/test_nil_guard_warn_parity.kl`（gh-170）：`str?`/可选函数/`if x==nil{return}`
  早退三形状，默认/-O2 双 RUN 断言 3 条 forced-unwrap 告警一致。

**回归**：`lit build/debug/test` **777 发现 / 774 通过 / 3 unsupported / 0 失败**
（基线 771/768/3，新增 6 例全过），`ctest -R '^c_'` 18/18；valgrind 死块编译 0 错误 0 泄漏
（日志 `/tmp/lit_full_gh166.log`）。

**残留差异（出范围，另开单）**：同一溢出错误 -O1 会重复打印（可达 O1=3/O2=1，死块 O1=2/O2=1），
存在性与位置已完全对齐，仅次数不同——属 -O1 通用去重缺陷，不在项 6 修，已另开 [gh-172](../issue-gh-172.md) 跟踪。

</details>

<details>
<summary>🔎 项 7 验证记录（2026-12-27，-g 只给 O1，O2 不用 -g）</summary>

**方法**：`koalac -g --write-klc --dump=locals`（O1）对 `koalac -g --ssa --write-klc --dump=locals`（O2）。
`--dump=locals` 与 .klc 名表同源（`write_klc.c:481 write_local_names`，所见即所写），名表即调试器 `p` 的依据。
复现文件：`test/test-run/test_debug_local_names.kl` 与 `/tmp/dn_const.kl`、`/tmp/dn_var1.kl`。

**实证对比**：

| 形状 | O1 -g | O2 -g（--ssa） |
|---|---|---|
| 非常量 let（`let a = p+100` 等 a/b/d/e） | 全在名表 | 全在（`ssa_copy_prop.c:108` 守卫生效） |
| 常量值 let（`let a = 100; let b = a+1`，含 var c/let d） | a/b/c/d 全在 | **只剩参数 p** |
| 重赋值 var（`var c = a+b; c = c+10`） | c 在 | **c 丢** |
| 单赋值 var（`var s = p+5`） | s 在 | **s 丢** |

**两条丢名路径**（均早于 de-ssa 清理，`ssa_copy_prop.c:108` 的 `simple_ra_enabled()` 守卫管不到）：
1. **SCCP 常量重写**：`sccp.c:841 replace_constants` 把折成常量的指令（含命名 let）RAUW 到全部使用点，
   let 失去使用被 DCE 删除；
2. **SSA 重命名 + DCE**：`ssa.c:298-311 build_ssa` 把 var 的读全部重命名为匿名 SSA 值，原 local 变只写；
   `kl_do_ssa`（ssa.c:406）紧随的 DCE 把只写 local 连同 stores 删除（单赋值 var 同样中招）。

**已有保护**：`ssa_copy_prop.c:108`（非常量 let 拷贝不转发）；`isel.c:493 allow_fixedslot`（命名局部不钉
调用槽，管线无关，O2 同样生效）。

**终端用户屏蔽**：`koala --debug -O2` 被驱动显式回落（`koala.c:95-101`，warning「-O2 ignored in --debug
mode」→ --opt），设计即「SSA is not mixed with -g / simple RA / no inline」（docs/koala_debug.md 的
debug 剖面为传统管线）。暴露面仅直接 `koalac -g --ssa`（不支持的组合）。

**用户定案（2026-12-27）**：`-g` 只给传统 opt 管线（O1）使用，O2/SSA 不用 -g；不补 SSA 侧守卫，
项 7 以验证结论收口。`koala --debug -O2` 的 warning 回落即现行政策的执行点，无需改动。

</details>

---

<details>
<summary>🧪 测试与验收</summary>

- 对拍套件 `test/test-ir/test_ssa_fold_parity.kl` 扩齐项 1/2/3/8 用例（RUN --opt/--ssa FileCheck）；
- 项 4/5 为三个 test-run 测试（test_number_move_no_prop / test_number_narrow_values / test_class_to_trait）启用 -O2 RUN 并全绿；
- 项 6 分歧锁定测试按对齐结果更新；
- 每项完成后 ./test-debug.sh 全量；全部完成后 ./test-asan.sh + ./test-release.sh；
- 验收：最小复现 -O2 通过；koala/math -O2 构建通过；19 包扫描恢复并记录结果；
  本单全部 checkbox 勾完后归档 issues.done.md。

</details>

---
<details>
<summary>✅ 项 8 验证记录：机制差异抽查（2026-12-27，无代码改动）</summary>

9 个探针 `/tmp/i8/p1…p9` 双管线对拍（`koalac --opt` vs `--ssa`，取末次
dead-code-elimination dump 的最终 IR + 运行 + `KOALA_JIT=0`），**语义全等价**，
差异仅为良性的强度/顺序：

| 探针 | 机制 | 结论 |
|---|---|---|
| p1 | ret 转发 | 等价 |
| p2 | var 拷贝 + 再赋值 kill | 等价 |
| p3 | 跨 BB phi | 等价 |
| p4 | let-let（OP_IR_LOCAL） | 等价 |
| p5 | let 捕获 var | 等价（O2 更强） |
| p6 | MAKE_INTF/UPCAST_INTF 单用 | 等价 |
| p7 | const-var 捕获 | 等价 |
| p8 | 循环携带 var | 等价 |
| p9 | 多赋值 var | 等价（按到达定义） |

**强度差异（非正确性）**：

- **O2 更强**：var 读 / let 捕获 var——SSA 按定义重命名；O1 刻意把非 const var
  拷贝转发限制在 `OP_RET`（`const_copy_prop.c:726-737`），避免非 SSA regalloc 的
  生命周期延长。
- **O2 更弱**：共享 `make_intf` 多 let——`build_ssa` 重命名所有 move 源含 let
  （`ssa.c:302-306`）→ `use_count==2`，`use_count==1` 守卫
  （`const_copy_prop.c:1275-1290`）两侧都不转发；O1 转发一个。

var 函数值一项强度不等价归 [gh-171](issue-gh-171.md)（方向 A·不修·归档）。
本项仅验证，无代码/测试改动。

</details>

---



<details>
<summary>✅ 项 9 验证记录：三套全量回归 + -O2 force 编译（2026-12-27）</summary>

编译器为项 5/6 修复后重建的 build/debug 版本（`ninja: no work to do`，koalac 链接时间
晚于 `sccp.c`/`ssa_copy_prop.c` 末次编辑）。

**三套全量回归**（`./test-debug.sh` / `./test-release.sh` / `./test-asan.sh`，均 clean 全量重建）：

| 配置 | lit 发现 | lit 通过 | unsupported | 失败 | ctest | sanitizer 报告 |
|---|---|---|---|---|---|---|
| debug | 777 | 774 | 3 | 0 | 18/18 | — |
| release | 777 | 774 | 3 | 0 | 18/18 | — |
| ASan | 777 | 774 | 3 | 0 | 17/17 | 0 |

3 条 unsupported 三套一致：`test_is_as_generic_no_self_import`（基线既有）+
`test_number_narrow_boundary`、`test_ssa_number_narrow`（项 4 ⏸ 遗留）。
ASan 全程 **0 条** AddressSanitizer/LeakSanitizer/runtime error/leak 报告。

**`-O2` force 编译**（`libs/koala/__ws__.toml` 临时 `options=["-O2"]`，`wombat build --force`
工作区模式）：**30/30 包**全部 `-O2` 编译（日志 30 条 `koala -c ... -O2`），
`30 built, 0 up to date`、RC=0、无 error/panic/assert；math/re/tls/sqlite3/readline 等
native 包产物齐全。验证后 ws 已还原 `options=["-O"]`（备份 `/tmp/ws_toml.item9.backup`）。

**最小复现**：`pub let INF = 1.0/0.0` + `pub let NAN = 0.0/0.0`，`koala -c -O2` 与 `-O1`
均 RC=0 产出 `.klc`（项 1 的 `isel.c:395` 崩溃已消除）。

项 9 三条验收（三套回归绿 / 最小复现 `-O2` 通过 / math `-O2` 构建通过）全部满足。
剩余 19 包 `-O2` 扫描与 ws/std/builtin 最终处置归项 10。

</details>

---


<details>
<summary>✅ 项 10 收尾记录：ws/dist 还原 -O 并重装（2026-12-27）</summary>

**命名子项核查**：

- **ws 还原**：`libs/koala/__ws__.toml` 已还原 `options=["-O"]`（项 9 临时改 `-O2`
  验证后还原），等于 git HEAD，`libs/` git 状态干净。
- **std/builtin 处置**：无待处置的未安装改动——`libs/std/__ws__.toml` 为 `-O`，
  `libs/std/builtin/__pkg__.toml` 的 `--ssa` 是**已提交的默认构建配置**（`git diff` 空），
  并非临时改动。
- **19 包 `-O2` 扫描**：已被 30 包 `-O2` 台账超越——所列 19 包逐包核对全部命中台账表
  （30/30 编译 + 119/119 测试全过），中断点 gh-167（readline）亦已修复，无需单独重扫。

**dist 处置（用户裁定：刷回 -O 并重装）**：因 `wombat build` 不带 `--force` 会因 `.klc`
缓存跳过（dist 时为 `-O2`），改用**工作区模式 `wombat build --force`**（继承 ws `-O`）：

- 安装当前修复版编译器（`cmake --build build/debug --target install`，RC=0）。
- `libs/std` 工作区 force 重建（`-O`）+ `wombat install std`（9 installed）。
- `libs/koala` 工作区 force 重建：**30 条 `koala -c ... -O`、0 条 `-O2`**，`30 built`、
  RC=0、无错；`wombat install koala`（44 installed）。
- 校验：源码 dist 与已安装产物 **md5 一致**（math/re 抽验），版本符号链接更新至
  koala-0.579。源码 dist、已安装工具链、ws 三者一致回到默认 `-O`。

项 10 完成。伞形单剩余项 4（⏸ 遗留待方案）与项 8（机制抽查已验证、待勾选），
全部勾完后归档。

</details>

---


<details>
<summary>📦 逐包台账：koala ws 编译 + 双轮测试（2026-12-27）</summary>

在 `libs/koala` 目录下逐包执行：`wombat build <pkg> --force` → `wombat test <pkg>`（JIT）
→ `KOALA_JIT=0 wombat test <pkg>`（no-jit）。编译器为本次修复后重建并安装的版本。
下表「编译」列标注该包编译命令实际使用的优化级别（取自 build 日志的 `koala -c` 命令原文）。

| 包 | 编译 | 测试（JIT） | 测试（no-jit） |
|---|---|---|---|
| argparse | ✅ O1 | 2/2 | 2/2 |
| base64 | ✅ O1 | 1/1 | 1/1 |
| binary | ✅ O1 | 1/1 | 1/1 |
| collections | ✅ O1 | 5/5 | 5/5 |
| crypto | ✅ O1 | 3/3 | 3/3 |
| csv | ✅ O1 | 1/1 | 1/1 |
| datetime | ✅ O1 | 5/5 | 5/5 |
| gzip | ✅ O1 | 1/1 | 1/1 |
| http | ✅ O1 | 10/10 | 10/10 |
| itertools | ✅ O1 | 12/12 | 12/12 |
| json | ✅ O1 | 8/8 | 8/8 |
| kldb | ✅ O1 | 无测试文件 | 无测试文件 |
| logging | ✅ O1 | 7/7 | 7/7 |
| math | ✅ O1 | 2/2 | 2/2 |
| random | ✅ O1 | 1/1 | 1/1 |
| re | ✅ O1 | 5/5 | 5/5 |
| readline | ✅ O1 | 6/6 | 6/6 |
| redis | ✅ O1 | 10/10 | 10/10 |
| shlex | ✅ O1 | 3/3 | 3/3 |
| socket | ✅ O1 | 7/7 | 7/7 |
| sse | ✅ O1 | 3/3 | 3/3 |
| sqlite3 | ✅ O1 | 6/6 | 6/6 |
| tarfile | ✅ O1 | 1/1 | 1/1 |
| time | ✅ O1 | 2/2 | 2/2 |
| tls | ✅ O1 | 3/3 | 3/3 |
| toml | ✅ O1 | 6/6 | 6/6 |
| uuid | ✅ O1 | 1/1 | 1/1 |
| wombat | ✅ O1 | 5/5 | 5/5 |
| zipfile | ✅ O1 | 1/1 | 1/1 |
| zlib | ✅ O1 | 1/1 | 1/1 |

**小计（O1 轮）**：30/30 包 force 编译通过；29 个有测试的包共 119 个测试文件，
JIT 与 no-jit 两轮均 119/119 全过，零失败（kldb 无测试文件）。

---

**`-O2` 轮（SSA 路径）**：在 `libs/koala` 下执行 `wombat build --force`（工作区模式，
`__ws__.toml` 设 `options = ["-O2"]`），日志中 **30 条 `koala -c` 命令全部带 `-O2`**，
结果 `30 built, 0 up to date`、RC=0、`dist/koala/*.klc` 共 30 个。测试分两个组合跑：

- **组合 A**：`-O2` 库 + `wombat test <pkg>`。注意 `wombat test` 的命令是 `koala --test`
  （`libs/koala/wombat/test.kl:30-37`），**不带 `-O2`**，即测试驱动仍是默认 `-O1`，
  只有被测的包产物是 `-O2`。
- **组合 B**：`-O2` 库 + `koala -O2 --test <file>`，逐文件跑，环境与 `wombat test` 一致
  （cwd 为 ws 父目录、`KOALA_PATH=dist/:原值`、`LD_LIBRARY_PATH=dist:原值`），
  测试驱动与被测产物**都走 SSA**。`wombat test` 无法传 `-O2`（命令在 `test.kl:30-37` 硬编码
  `koala --test`），所以这一轮绕过 wombat、直接调 koala，语义是「用 `-O2` 编译测试文件并执行」。

  实证（同一文件 `koala/re/test/test_split.kl`，加 `--dump=ssa` 对比）：

  | 命令 | 输出行数 | SSA 阶段 dump 数 |
  |---|---|---|
  | `koala --test --dump=ssa` | 8 | 0 |
  | `koala -O2 --test --dump=ssa` | 1203 | 21 |

  后者 dump 的是测试文件自身的函数（`--- IR Dump After ssa [@test_split_basic] ---`、
  `[@test_split_maxsplit]` 等），随后 `Result: 6 passed, 0 failed` —— 证明测试文件确实
  经 `-O2`/SSA 编译后执行，而不是只让被测库走 `-O2`。

两个组合各跑 JIT 与 `KOALA_JIT=0` 两轮，逐包结果如下（A/B 计数相同）：

| 包 | -O2 编译 | A: JIT | A: no-jit | B: JIT | B: no-jit |
|---|---|---|---|---|---|
| argparse | ✅ | 2/2 | 2/2 | 2/2 | 2/2 |
| base64 | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| binary | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| collections | ✅ | 5/5 | 5/5 | 5/5 | 5/5 |
| crypto | ✅ | 3/3 | 3/3 | 3/3 | 3/3 |
| csv | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| datetime | ✅ | 5/5 | 5/5 | 5/5 | 5/5 |
| gzip | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| http | ✅ | 10/10 | 10/10 | 10/10 | 10/10 |
| itertools | ✅ | 12/12 | 12/12 | 12/12 | 12/12 |
| json | ✅ | 8/8 | 8/8 | 8/8 | 8/8 |
| kldb | ✅ | 无测试文件 | 无测试文件 | 无测试文件 | 无测试文件 |
| logging | ✅ | 7/7 | 7/7 | 7/7 | 7/7 |
| math | ✅ | 2/2 | 2/2 | 2/2 | 2/2 |
| random | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| re | ✅ | 5/5 | 5/5 | 5/5 | 5/5 |
| readline | ✅ | 6/6 | 6/6 | 6/6 | 6/6 |
| redis | ✅ | 10/10 | 10/10 | 10/10 | 10/10 |
| shlex | ✅ | 3/3 | 3/3 | 3/3 | 3/3 |
| socket | ✅ | 7/7 | 7/7 | 7/7 | 7/7 |
| sse | ✅ | 3/3 | 3/3 | 3/3 | 3/3 |
| sqlite3 | ✅ | 6/6 | 6/6 | 6/6 | 6/6 |
| tarfile | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| time | ✅ | 2/2 | 2/2 | 2/2 | 2/2 |
| tls | ✅ | 3/3 | 3/3 | 3/3 | 3/3 |
| toml | ✅ | 6/6 | 6/6 | 6/6 | 6/6 |
| uuid | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| wombat | ✅ | 5/5 | 5/5 | 5/5 | 5/5 |
| zipfile | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |
| zlib | ✅ | 1/1 | 1/1 | 1/1 | 1/1 |

**小计（-O2 轮）**：30/30 包 `-O2` force 编译通过（含 math/re/socket/tls/sqlite3/readline 等
native 包）；119 个测试文件在组合 A、组合 B 下，JIT 与 no-jit 各轮均 **119/119 全过，零失败**
（计数口径为「文件进程退出码为 0」）。

> ✅ 计数口径的一处既有空洞已修（2026-12-27，与本次 SSA 改动无关，`-O1` 原先同样如此）：
> `libs/koala/re/test/test_unicode.kl` 原有 7 个 `func test_*` 但**没有任何 `@test` 属性**
> （同目录其他文件逐个都有），`koala --test` 收集到 0 个用例，stdout 为空、RC=0，
> 于是被计为 PASS 但实际一个断言都没跑（当时 238 份组合 B 日志中 236 份有 `All tests passed`，
> 缺的 2 份正是该文件的 JIT/no-jit 两轮）。
>
> 修复：按同目录约定给这 7 个函数逐个补 `@test`（仅此一处改动，未动断言内容）。
> 复验：`koala -O2 --test koala/re/test/test_unicode.kl` 在 JIT 与 `KOALA_JIT=0` 下均
> `Running 7 tests` → `Result: 7 passed, 0 failed`；re 整包 5 个文件在 `-O2` 双轮下
> 断言数为 45 + 15 + 6 + 21 + 7 = **94 全过**，`-O1` 的 `wombat test re` 仍 5/5。
> 至此 koala ws 的 119 个测试文件都真实执行了断言，不再有「空跑计 PASS」的文件。
>
> 修复后又整套复跑一遍（`wombat build --force` + 组合 B 双轮）：`BUILD_RC=0`、30 条 `-O2`
> 编译命令、30 个 `.klc`，30 包 **JIT 119/119、no-jit 119/119**，失败记录文件 0 字节；
> 238 份测试日志中 **238 份**都有 `All tests passed`（修复前为 236/238），
> `re.test_unicode` 两轮均 `Result: 7 passed, 0 failed`。

**结论（限定范围）**：本次 SSA 修复（gh-166 项 1/2/3 + gh-167）后，`koala` 工作区 30 个包
**可以用 `-O2` 编译，且 `-O2` 产物在 `-O1` 与 `-O2` 两种测试驱动下、JIT 与 no-jit 均全绿**，
可作为后续收口的基线，无需每次重跑（编译器或包源码变更时再刷新本台账；项 5 修复后编译器已变更，收尾项 9/10 时刷新）。
补齐 `re/test_unicode.kl` 的 `@test` 后，119 个文件**每个都真实执行了断言**
（`kldb` 无测试文件，仅验证编译），不存在「空跑计 PASS」。
该结论**只覆盖 koala ws 的现有用例**，不代表 `-O2` 全面可用：本单项 4（内联后窄化整型双常量
折叠）的 `-O2` isel 崩溃遗留待方案（项 5 恒等 cast 已于 2026-12-27 修复，晚于本台账），`libs/std` 与 builtin 的 `-O2`
也未在此台账内验证。

台账运行现场：`libs/koala/__ws__.toml` 的 `options = ["-O2"]`（原文件备份 `/tmp/ws_toml.backup`），
`libs/koala/dist` 当前是 `-O2` 产物且尚未 `wombat install`；是否恢复默认选项并重装，按项 10 收尾时定。
另注：带包名的 `wombat build <pkg> --force` 走单包加载、不继承 ws `options`，编译仍是 `-O1`
（上面 O1 轮即此情形），`-O2` 编译要用不带包名的 `wombat build --force`。

</details>

---

<details>
<summary>🔗 关联</summary>

- 吸收 [gh-160](issue-gh-160.md)：一二期成果（格重写、INLINED 豁免、nil unwrap、str 比较、
  invert_cmp float 排除、range 字段、global 传播、诊断迁移）保留；三期剩余项 = 本单项 1/2；
- 吸收 [gh-164](issue-gh-164.md)：两项 = 本单项 4/5；math 触发源已确认属项 1（与内联无关）；
- [gh-159](issue-gh-159.md) 的 uint 变号 cast 注记已过时（本单审计实证对齐）；
- [done/issue-168](issue-168.md)（-g let 名字，O1 侧）= 项 7 的参照修法；
- [gh-168](../issue-gh-168.md)：项 2 的编译期/运行时分裂（折叠带负数调整、运行时纯 fmod），记录备查暂不修。
- [issue-gh-167](issue-gh-167.md)：逐包 `-O2` 扫描 readline 时发现的 de-ssa phi coalescing use-before-def（独立缺陷，非对齐项）。

</details>