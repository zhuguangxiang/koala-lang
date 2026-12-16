# 158. 无类型标注的函数参数导致 koalac 编译崩溃（SIGSEGV）

← 返回 [问题索引](issues.summary.md)

**状态清单**

- [ ] 修复：无类型参数函数编译崩溃（最小复现 `func f(n) { print(n) }`）
- [ ] 确认：无返回类型标注但含 `return` 时报「function 'f' has no return value」是否为预期设计（报错文案有歧义）
- [ ] 新增回归测试：无类型参数应报友好错误而非崩溃；带类型参数函数内 for-in 正常

---

### 详细描述

---

<details>
<summary>🔍 现象</summary>

函数参数不带类型标注时，`koalac` 被 **signal 11（SIGSEGV）** 杀死，退出码 255，无任何语法/语义诊断输出：

```text
koala: 'koalac' killed by signal 11
```

与函数体内容无关：纯算术、纯 `print`、for-in 迭代字符串/列表/range 均崩溃。发现于编写文档校验脚本（`func slug(t)` 内迭代字符串）时。

</details>

<details>
<summary>🧪 最小复现</summary>

```koala
func f(n) {
    print(n)
}
f(3)
```

运行 `koala repro.kl` → `koalac` SIGSEGV。

</details>

<details>
<summary>📋 边界矩阵（已逐一实证）</summary>

| 变体 | 签名 | 函数体 | 结果 |
|---|---|---|---|
| a6 | `func f(t str) str` | for-in 字符串 + return | ✅ 正常 |
| a9 | `func f() int` | for-in 字面量 + return | ✅ 正常 |
| a2/a3/a4/a7 | `func f(x)` 无类型参数 | for-in 参数/局部 str/list/range | 💥 SIGSEGV |
| a8 | `func f(n)` 无类型参数 | 纯算术 + return | 💥 SIGSEGV |
| a11 | `func f(n)` 无类型参数 | 仅 `print(n)`，无 return | 💥 SIGSEGV |
| a5/a10 | `func f()` 无参数、无返回类型 | 含 `return` | ❌ 报「function 'f' has no return value」（并非崩溃） |
| b/c | 顶层代码 | for + break / while + continue | ✅ 正常 |

结论：**崩溃触发条件是无类型标注的函数参数**，与循环、迭代对象种类、return 均无关；带完整类型标注的函数内 for-in（含字符串迭代）完全正常。

</details>

<details>
<summary>🧭 根因初步分析</summary>

疑似类型推断/ lowering 阶段对无类型参数取类型信息时解引用空指针。a5/a10 的「no return value」报错路径能正常走到语义诊断，说明无返回类型的检查存在；无类型参数则缺少对应的防御检查，直接进入后续阶段崩溃。具体崩溃点待 gdb/ASAN 构建定位。

</details>

<details>
<summary>💥 影响</summary>

- 用户漏写参数类型时得不到友好报错，直接编译器崩溃，且 stderr 只有 signal 提示，难以自查；
- 顶层脚本不受影响；带类型标注的函数不受影响；
- 本次文档校验脚本已改用带类型标注签名绕开。

</details>

---

### 修复方案

---

<details>
<summary>🛠️ 建议修复策略</summary>

1. 用 Debug/ASAN 构建跑最小复现，gdb 定位空指针解引用位置；
2. 若语言要求参数必须带类型：在语义检查阶段对无类型参数报友好错误（参照 a5/a10 的诊断路径），杜绝进入 lowering；
3. 若计划支持类型推断参数：补齐推断逻辑，推断失败时报错而非崩溃；
4. 顺带确认 a5/a10 的报错文案：函数明明有 `return` 语句，「has no return value」易误导，建议改为「缺少返回类型标注」之类的表述（若属预期设计）。

</details>

<details>
<summary>✅ 建议新增测试</summary>

- `test-run/test_untyped_param_error.kl`：无类型参数函数应产生稳定的语法/语义报错（CHECK 报错文案），不得崩溃；
- `test-run/test_typed_func_str_iter.kl`：`func f(t str) str` 内 for-in 字符串迭代 + 拼接 + return，验证正常路径；
- 报错文案若调整，同步覆盖 a5/a10 场景。

（按规则等待明确指令后再新增。）

</details>
