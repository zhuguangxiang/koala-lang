# gh-165. readline.input 交互 PTY 下崩溃：JIT 段错误 / 解释器 to_obj 断言（tag>65）

← 返回 [问题列表](../issues.summary.md)

- [x] 已定位：陈旧 dist 字节码（重构期间中间态增量编译产出的 `readline.klc`），当前源码无缺陷
- [x] 干净重建工具链重新生成 `readline.klc` 后 readline 全部测试绿（无需代码修复，无源码级回归用例可加）
- [x] `test_readline_exit_seq.kl` 在 PTY 下稳定通过（debug/release/asan 三配置）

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
<summary><b>2️⃣ 定位过程（gdb 现场 + 对照再生，2026-12-26）</b></summary>

- 非 PTY 同样稳定复现：`koala --no-jit --test libs/koala/readline/test/test_editor.kl`
  触发同一断言；readline 包 6 个测试文件当时全部段错误。
- gdb 现场：崩溃在 `Editor$_edit` 的 `OP_GET_FIELD`（`vm_ops.h:650`），
  `regs[2] = {tag = 0}`（未初始化寄存器），`off = 0`——旧 dist 字节码里
  字段读取的对象寄存器从未被写入。
- `readline.klc` 由干净重建（`test-debug.sh` 含 `--target clean`）后的工具链
  重新生成（2026-12-26 20:28），readline 与编译器源码零改动，随后：
  `test_editor.kl` JIT / `--no-jit` 双通过；readline 全部 229 测试 × 2 轮通过；
  lit `test_readline_exit_seq.kl` 三配置通过；用户独立跑全量亦通过。
- 结论：崩溃来自重构期间中间态增量编译产出的陈旧 dist 字节码，非当前源码缺陷。
  坏 klc 已被覆盖，无法字节级对照，根因为强旁证推断。

</details>

---

### 修复方案

<details>
<summary><b>🛠 处置（无需代码修复）</b></summary>

干净重建工具链并重新生成 dist 即消除。注意 wombat 的 `same_toolchain` 只比较
版本号：同版本、不同内容的编译器不会触发 dist 重建，这是坏 klc 得以留存的机制；
如遇同类现象可 `wombat build --force` 强制重建。

</details>

<details>
<summary><b>✅ 验收（2026-12-26）</b></summary>

- debug/release/asan lit 760/761（1 unsupported），C 测试 18/18（asan 17/17），无 sanitizer 报错
- 全量库编译 + 测试：403 个测试文件零失败（readline 全过、wombat 指纹 8/8）
- 用户独立运行全量确认通过

</details>

<details>
<summary><b>🔗 关联</b></summary>

- gh-142（`b5bf2575`）：readline line-mode 退出不重置光标，本测试为其回归测试。
- 与 [gh-160](issue-gh-160.md)（SSA SCCP 常量折叠/诊断，仅 -O2）无关，readline 走默认 -O1。

</details>