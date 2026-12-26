# gh-165. readline.input 交互 PTY 下崩溃：JIT 段错误 / 解释器 to_obj 断言（tag>65）

← 返回 [问题列表](issues.summary.md)

- [ ] 定位 `_edit` 交互路径中被 `to_obj` 误当对象/接口的原始值并修复
- [ ] 新增非 PTY 可复现的 `to_obj` 断言回归用例
- [ ] `test_readline_exit_seq.kl` 在 PTY 下稳定通过

> GitHub：https://github.com/zhuguangxiang/koala-lang/issues/165

---

### 详细描述

<details>
<summary><b>1️⃣ 现象与最小复现（2026-12-26 debug 构建实测）</b></summary>

`test/test-run/test_readline_exit_seq.kl`（gh-142 回归测试）在 PTY 下运行
`koala/readline` 的 `readline.input` 时崩溃，默认 `-O1`（`--opt`）管线：

- 默认 JIT：进入 raw 模式、回显输入后 SIGSEGV（core dumped），`got: hi` 未输出。
  gdb 栈顶在 JIT 生成码（无符号），经 `kl_call_code`（`src/runtime/eval.c:399`）。
- `--no-jit` 解释器：`include/runtime/object.h:316: to_obj: Assertion
  '((v)->tag > (64 + 1))' failed`（`intf_to_obj` 的 `is_intf` 断言），即把一个
  原始值（tag<=65）当对象/接口取 `obj`。

最小复现：

```kl
import "koala/readline"
func main() {
    let s = readline.input("> ")
    if s != nil { print("got: " + s) }
}
```

```sh
env TERM=xterm sh -c "(sleep 0.5; printf 'hi\n'; sleep 0.5) | script -qec 'koala repro.kl' /dev/null | cat -v"
# JIT: Segmentation fault (core dumped)
# --no-jit: to_obj 断言失败
```

最小 PTY `print` 程序正常，崩溃专属 readline 交互编辑路径（`editor.kl` `_edit`）。
PTY 计时敏感：全量回归首跑曾偶发通过，单独重跑稳定复现。

</details>

<details>
<summary><b>2️⃣ 归属分析（与 gh-160 二期无关）</b></summary>

- readline 走默认 `-O1`（`koala.c:92` → `--opt` → `kl_optimize`），gh-160 二期只改
  `kl_ssa_opt`（`-O2`）与 `sccp_gvn_fixpoint`，`kl_optimize` 管线未动。
- `const_copy_prop.c` 仅把 `klr_fold_range_field`/`klr_fold_seq_get` 查表写回
  `do_const_range_fold`/`do_const_tuple_fold`（行为等价），readline 无 range/tuple
  字段访问，不受影响。
- `args.c` 仅 `-O2` 帮助文本；`isel.c` 仅注释。
- 崩溃在 `to_obj`（`object.h:313`）：`is_ref(v)` 为假时走 `intf_to_obj`，断言
  `is_intf(v)`（tag>65）失败——readline 把原始值当对象/接口。属 readline/runtime
  值表示的预存缺陷。

</details>

---

### 修复方案

<details>
<summary><b>🛠 建议修复策略</b></summary>

1. 定位 `editor.kl` `_edit` 交互路径中被 `to_obj` 误当对象/接口的原始值
   （疑似 `str?`/key 结构或 optional 解包处理）。
2. 修正该值的类型表示/解包，使 JIT 与解释器一致。
3. 新增非 PTY 可复现的 `to_obj` 断言回归用例（避免 PTY 计时 flaky）。
4. 修复后 `test_readline_exit_seq.kl` 在 PTY 下稳定通过。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- gh-142（`b5bf2575`）：readline line-mode 退出不重置光标，本测试为其回归测试。
- 与 [gh-160](done/issue-gh-160.md)（SSA SCCP 常量折叠/诊断，仅 -O2）无关，仅在全量回归中暴露。

</details>
