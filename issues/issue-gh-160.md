# gh-160. SSA 管线缺少 const_copy_prop.c 的多数常量折叠与编译期诊断

← 返回 [问题列表](issues.summary.md)

- [x] 一期：`kl_ssa_opt` 在 SSA 构建前补跑 `const_copy_prop` pass，消除 `-O1`/`-O2` 编译期诊断差异（含 pm 拆分防重复报错、errors 短路、isel 绕行复评、双 RUN 报错/折叠对照测试）
- [ ] 二期：cast 诊断与比较/取反等规则并入 `fold.c` + SCCP，覆盖 unroll/inline 后的再折叠（可达才报错、INLINED 豁免）
- [x] 全量回归：`./test-debug.sh` + `./test-asan.sh` 双绿

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/160
>
> GitHub 镜像先建（2026-12-25），本详情页为后补的本地事实源（2026-12-26），同号同标题。
> 注意：与存量本地编号 [issue-160](issue-160.md)（JIT frame clear 开销，GitHub gh-123）**无关**，仅编号撞车。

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
- unroll 的 peel + re-fold 走 `sccp_gvn_fixpoint`，新暴露的常量同样享受不到完整折叠/诊断规则（二期覆盖）。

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
<summary><b>🧩 二期：规则并入 fold.c + SCCP（覆盖 unroll/inline 后再折叠）</b></summary>

1. 把 `check_*_cast_valid`、`invert_cmp`、str/类对象比较、range/tuple 字段折叠抽到 `fold.c`（或新增 `fold_diag.c`），`const_copy_prop` 与 SCCP 共用，消除两套语义。
2. SCCP `eval_insn` 接入诊断：只对可达代码报错（SCCP 本身只评估可达边，天然满足）；带 `KLR_INSN_FLAGS_INLINED` 的指令豁免报错、留给运行时（沿用 `const_copy_prop` 现有规则），避免内联死分支误报。
3. 全局常量传播在 SSA 形态下的接入方式单独评估（GVN 可能已覆盖部分）。
4. 验收：unroll 后 `sccp_gvn_fixpoint` 能对新暴露常量折叠/报错；一期用例在二期实现下仍全过。

</details>

<details>
<summary><b>⚠️ 风险与边界</b></summary>

- `const_copy_prop` 按非 SSA IR 编写，必须在 `kl_do_ssa` 之前跑（一期位置保证）；不得挂到 exit pm。
- 同一 insn 二次报错：pm 拆分解决。
- SSA 路径多一个 pass 的编译耗时：与 `kl_optimize` 同量级，可接受。
- 二期改动 SCCP 报错路径时注意 `lv_bottom`（不可折）与「未评估」的区分，不可把 TOP/BOTTOM 当常量报错。

</details>

<details>
<summary><b>✅ 验收清单</b></summary>

一期：

- [x] `kl_ssa_opt` 预处理加 `const_copy_prop` + errors 短路 + pm 拆分
- [x] 报错对照测试（`--opt`/`--ssa` 双 RUN：div0、cast 溢出、移位越界）
- [x] 折叠对照测试（str==、range.end、`!(a<b)`、全局常量传播）
- [x] `isel.c:1044` 绕行复评（删除或更新注释）

二期：

- [ ] cast 诊断/比较取反/str·类对象比较等规则并入 `fold.c`，SCCP 共用
- [ ] SCCP 诊断接入（可达才报错 + INLINED 豁免）
- [ ] unroll 后再折叠覆盖验证

收尾：

- [x] `./test-debug.sh`、`./test-asan.sh` 全量回归双绿
- [x] `docs/koala_ssa_opt.md` 开关/管线说明同步

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [gh-161](done/issue-gh-161.md)（已修复）：phi coalescing CFG 干涉，同属 SSA 质量线；其 CLI 配套把驱动 `--ssa` 退役为 `-O2`，本单复现命令中 `--ssa` 均指 `koalac` 编译器开关。
- `docs/koala_ssa_opt.md` §6 #2（SSA 内 copy prop / 冗余 phi 删除）相邻但独立。
- 与存量 [issue-160](issue-160.md)（gh-123，JIT frame clear）无关，仅编号撞车。

</details>