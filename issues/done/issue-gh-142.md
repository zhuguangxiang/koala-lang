# gh-142. readline 行模式退出时无条件写全屏恢复序列导致光标 home

← 返回 [问题索引](../issues.summary.md)

- [x] 已修复（2026-12-20）：行模式 readline（`readline.input`，含 kldb v2）真终端退出仅写 `\x1b[?2004l`，光标不再 home
- [x] 已补测试：`test/test-run/test_readline_exit_seq.kl`（script 真 pty + cat -v 抓包，断言退出尾部仅 `^[[?2004l`、全程无 `^[[r`/`^[[?1049l`；旧库敏感性验证复现 bug、新库通过）

---

### 详细描述

<details>
<summary>🐛 现象</summary>

行模式 readline（`readline.input`，含 `koala --debug` 的 kldb v2）在真终端下，程序正常退出后光标位置错乱：shell 提示符/光标跳到屏幕左上角，而非输出末尾的新一行。

最小复现（无需 kldb）：

```koala
import "koala/readline"
func main() {
    let s = readline.input("> ")
    if s != nil { print("got: " + s) }
}
```

真终端运行、输入 `hi` 回车，`got: hi` 之后光标回到屏幕首页。pty 抓包退出尾部字节为 `\x1b[r\x1b[?1049l\x1b[?2004l`。

</details>

<details>
<summary>🔍 根因</summary>

`libs/koala/readline/native/readline_shim.c` 的 `RESTORE_SEQ = "\x1b[r\x1b[?1049l\x1b[?2004l"` 由 `tty_raw_on` 注册的 `atexit`（及致命信号处理器）在退出时无条件写出：

- `\x1b[r`（DECSTBM 重置滚动区）在多数终端会把光标移回原点 (1,1)；
- `\x1b[?1049l`（离开备用屏）切回主屏并恢复进入备用屏时保存的光标。

这套序列是给未来的 `koala/tui` 全屏应用（进入备用屏 + 设滚动区）准备的；行模式 readline 从未进入备用屏/设滚动区，退出时写它反而把光标 home。当前仓库无任何 `restore_on_exit`/`1049h` 调用方（koala/tui 尚未落地），故全屏恢复序列目前无人真正需要。

</details>

---

### 修复方案

<details>
<summary>🛠 建议修法</summary>

把全屏恢复改为按需：新增 `g_screen_restore` 标志，仅当显式调用 `tty_restore_on_exit()`（TUI 入口）时置位。`write_restore_seq()` 据此选择：

- 置位（TUI）：写完整 `RESTORE_SEQ`；
- 未置位（行模式 raw）：仅写 `\x1b[?2004l`（关 raw 开启的括号粘贴）+ 恢复 termios。

`restore_at_exit` 与 `fatal_signal` 共用 `write_restore_seq`，均尊重该标志。行模式退出不再 home 光标；TUI 落地后调用 `restore_on_exit()` 仍获完整恢复。

影响文件：`libs/koala/readline/native/readline_shim.c`（重建 `libkoala_readline.so`）。

</details>

<details>
<summary>🧪 建议新增测试</summary>

readline 自带 test 增 pty 用例：行模式 `input` 正常退出后抓尾部字节，断言仅含 `\x1b[?2004l`，不含 `\x1b[r`/`\x1b[?1049l`；并跑全量回归确认 koala/tui 相关（若有）不受影响。

</details>

<details>
<summary>✅ 已落地（2026-12-20）</summary>

- `readline_shim.c`：新增 `g_screen_restore` 标志，仅 `tty_restore_on_exit()`（TUI 入口）置位；`write_restore_seq()` 置位写完整 `RESTORE_SEQ`，未置位（行模式 raw）仅写 `PASTE_OFF_SEQ`（`\x1b[?2004l`）+ 恢复 termios；`restore_at_exit` 与 `fatal_signal` 共用该函数，均尊重标志。头注释同步修正（原「备用屏外该序列为 no-op」说法有误：DECSTBM 重置会 home 光标）。
- `native.kl`：`tty_restore_on_exit` 注释补充「opting-in 全屏恢复序列；行模式 raw 自装同款钩子但仅关括号粘贴」语义。
- 测试 `test/test-run/test_readline_exit_seq.kl`：`script -qec` 真 pty 跑 `readline.input`，`cat -v` 把 ESC 显形为 `^[` 供 FileCheck 断言。两个落地陷阱已写入用例注释：① `timeout` 须 `--foreground`（默认 setpgid 使 koala 成 pty 后台进程组，读终端被 SIGTTIN/SIGTTOU 停住）；② FileCheck 转义序列模式须放 `{{}}` 正则块（块外按固定串处理，`\?` 会被二次转义成「可选反斜杠」）。
- 敏感性验证：修复前的已安装库跑同一 pty 管道，退出尾部复现 `^[[r^[[?1049l^[[?2004l`（用例能抓住回归）；修复后仅 `^[[?2004l`。
- 回归：全量 lit 733 过 + 1 unsupported / 734（含新用例）；debug 用例 `KOALA_THREADS=1/4` 各 21/21；libs koala 工作区 JIT 开/关各 118/118（29 包）；`install-debug.sh` 重装后 plain `koala` 真 pty 复验尾部仅 `^[[?2004l`。

</details>

<details>
<summary>🔗 关联</summary>

- [gh-141](../issue-gh-141.md)：kldb v2 交互增强接入 readline 行编辑，本 bug 在其真终端调试时暴露。
- GitHub: zhuguangxiang/koala-lang#142。

</details>
