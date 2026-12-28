# 62. `build_intern` 操作数个数溢出 `nargs:8` 上限

← 返回 [问题列表](../issues.summary.md)

- [x] 已关闭（2026-12-28）—— `build_intern` 已从编译器移除，各构造路径的溢出均有编译期拦截，边界实测通过

> 来源：`docs/Koala_TODO.md` §26（待施工）

---

### 详细描述

<details>
<summary><b>📐 原编码约束（历史）</b></summary>

`OP_BUILD_INTERN` 的指令格式为 `| op:8 | rd:8 | tag:8 | nargs:8 |`，操作数个数只占 8 位
（0–255）；VM 侧 `do_build_intern()` 不做范围校验，isel（`isel_lower_build_intern`）/ parser
亦无上限诊断，溢出 / 截断后的 `nargs` 会静默进字节码。

</details>

<details>
<summary><b>🔄 现状：op 已移除，构造路径全部改写</b></summary>

`OP_BUILD_INTERN` 已从 `opcode_list.h` / isel / VM 删除（仅 `irgen.c` 留一条历史注释）：

| 容器 | 现路径 | 上限保护 |
|---|---|---|
| list | `new` + `call @list:__init__`（实参展平） | `OP_CALL` nargs 仍 8 位，但寄存器检查先行拦截 |
| map | `new` + `call @dict:__init__` + 逐对 `seq.set` | 每条 `seq.set` 仅 3 槽，无操作数上限 |
| tuple | 全常量进常量池；否则 `build_tuple`（nargs 12 位） | `lower_build_tuple_opers` 显式 panic 兜底 + 寄存器检查 |
| bytes | `bytes.from_bytes(lit)` 静态调用拷贝 | 单实参，无上限问题 |

- 寄存器检查：`lsra.c` / `simple_reg_alloc.c` 的 `nlocals + max_call_args > 256` 报编译错误
  （带函数名与寄存器数），先于编码拦截。
- `lower_operands.c` 的 `lower_build_tuple_opers`：12 位 immediate 上限（4095）显式 panic，
  实际不可达（256 寄存器检查先行）。

</details>

<details>
<summary><b>🧪 边界验证（2026-12-28，koala 0.579.0 build 609，/tmp/issue62/）</b></summary>

- 254 元素 list 字面量：正常（self + 254 = 255 实参，恰好满 8 位）。
- 255 元素 list 字面量：`let` / 表达式 / 直接作实参 / `return` 四种写法全部报
  `needs 257 registers (1 locals + 256 call args), more than 256`（call 结果寄存器恒计入
  nlocals，`0 locals + 256` 的漏网组合构造不出来）。
- 300 元素 list：同上清晰报错。
- 5000 元素非常量 tuple：报 `needs 5000 registers (0 locals + 5000 call args), more than 256`。
- 5000 元素全常量 tuple：走常量池 `klr_const_tuple`，无指令、无上限，正常输出。
- `print` 256 实参：走专用 `OP_PRINT`（非 `OP_CALL`），正常。
- 用户变参函数 256 实参：parser 打包为单 tuple 实参，不触及 nargs 上限。

</details>

---

### 修复方案

<details>
<summary><b>✅ 结论</b></summary>

原验收两条均满足：溢出在编译期报错（不再静默截断进字节码）；报错带函数名与数量。
`cgen.c` 的 `nargs & 0xFFu` 截断对 `OP_CALL` 实际不可达。本单关闭。

</details>

<details>
<summary><b>📎 已知限制（不阻塞关闭）</b></summary>

- 报错为函数级（寄存器数），不带字面量源位置与元素个数；如需更友好诊断可另立条目。
- 254/255 边界无回归测试固化（复现脚本在 /tmp，未入库）；如需补测按规则另行指令。
- 后续决策（2026-12-28，用户裁定，暂未实施）：拟把 `OP_CALL` 的 nargs 上限收紧为 **64**
  （仅 OP_CALL，`build_tuple` / `print` 等其余指令不动）；实施时另立条目。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#57](../issue-57.md)（容器协议指令族）：原预期「给 `build_intern` 换更宽指令格式」，
  实际以「移除 op + 普通构造路径」落地。
- GitHub 镜像 #38（见 [github-mapping.md](../github-mapping.md)）。

</details>
