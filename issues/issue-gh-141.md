# gh-141. kldb v2：主循环迁移到 Koala（libs/koala/kldb）+ 命令行增强 + 协程支持

← 返回 [问题索引](issues.summary.md)

- [x] 步骤 1 调研：输入不让出协程、native 符号可见性、`link "koala"` 内建绑定（§10.2）
- [x] 步骤 2 C 侧只新增：回调注册 `kl_dbg_register`、原语导出、yield 保护；`dbg_cmd_loop` 留后备
- [x] 步骤 3 `libs/koala/kldb` 与 v1 命令集对齐，现有 lit 零修改通过，成为默认路径
- [x] 步骤 4 交互增强：4a help/前缀唯一匹配/alias/unalias；4b 真终端 readline 行编辑/历史/Tab 命令名补全
- [x] 步骤 5a 断点管理：enable/disable/ignore/tbreak/info break（v1 后备同步接入）
- [ ] 步骤 5b 条件断点 `b <spec> if <cond>`（**暂缓**，用户 2026-12-20 决定）
- [x] 步骤 5c 查看增强：`info locals/args/frame`、`l <n>`/`l <file>:<n>`、`locals()` 原语（`display <expr>` 暂缓，用户 2026-12-20 决定）
- [ ] 步骤 5d `set <名字>=<值>`（关闭 gh-139，`p` 保持只读；**暂缓**，用户 2026-12-20 决定）
- [ ] 步骤 5e Tab 补全局部名/模块:函数（依赖 5c 的 `locals()` 原语；**暂缓**，用户 2026-12-20 决定）
- [ ] 步骤 6 协程：提示符 `(kldb gN)`、`info tasks`、`task <id>`、按 G 断点 + 冻结 lit（**暂缓**，用户 2026-12-20 决定）
- [ ] 步骤 7 脚本与 tty：`source <file>`、`--debug-cmds=<file>`、`--debug-tty=<path>`
- [ ] P2 输入路径加固（R2/R3）：`kldb.read_byte()` 原语 + `_KldbTerminal` 统一管道/交互（**暂缓跟踪**，用户 2026-12-20 决定）
- [ ] P3 A′ 架构决策文档 + gh-141 回填（**暂缓跟踪**，用户 2026-12-20 决定）

---

### 详细描述

<details>
<summary>🎯 目标</summary>

把 kldb 的主命令循环从 C（`src/runtime/debug.c` 的 `dbg_cmd_loop`）迁移到 Koala（新包 `libs/koala/kldb`），C 侧只保留回调注册、原语导出与 yield 保护，`dbg_cmd_loop` 作为缺包时的后备。在此基础上做命令行增强（help/前缀/alias、readline 行编辑/历史/补全、断点管理、查看增强、`set`）与协程支持（提示符 ID、`info tasks`、`task <id>`、按 G 断点）。v1 全部命令名与输出格式保持不变，现有 lit 零修改通过。设计见 `docs/koala_debug.md` §10。

</details>

<details>
<summary>🧭 架构与关键约束</summary>

- **断点状态唯一事实源在 C**：`dbg.bps` 由 dispatch hook 在 `dbg.lock` 下扫描；Koala 只做命令分发，经 `@native` 原语调用 C。`Breakpoint` 记录含 `enabled`/`ignore`/`temporary`/`hits` 等字段。
- **冻结语义**：kldb 读命令必须同步阻塞、绝不 yield。管道走 `os.RawReader(0)` 逐字节读（不偷程序 stdin、不 yield）；真终端走 `readline.input`（经 `sys.stdin` BufReader over RawReader(0)，底层阻塞读不 yield）。停住的 G 持 `dbg.lock` 期间其他 G 冻结。
- **加载时机**：`src/runtime/vm.c` `run_main` 在 main 首指令前 `kl_load_module("koala/kldb")`，模块 init `register(on_stop)`；缺包则警告并退回 v1 C 循环。
- **native 绑定**：`link "koala"` 内建绑定（debug/release 无 `-fvisibility=hidden`，`koala_out` 带 `-rdynamic`），原语在 `kldb_native_lib_init` 注册，`@native` 声明镜像之。
- **GC 安全点**（gh-143 已修）：`dbg_lock_acquire` 长等待用 `kl_enter_safepoint` 包裹，等锁线程计入安全点，避免提示符分配触发 GC 时三角死锁。

</details>

<details>
<summary>✅ 已实施</summary>

- **步骤 1–3**：调研结论（§10.2）；C 侧 `kl_dbg_register` + 原语 + yield 保护；`libs/koala/kldb` 包对齐 v1 命令集，成为默认路径，现有 lit 零修改。
- **步骤 4a**：`help [cmd]`、命令前缀唯一匹配（`fin`→`finish`，歧义报 `ambiguous command`）、`alias`/`unalias`（全行展开、带参追加、循环上限 10）。`test_debug_v2_cmd.kl`。
- **步骤 4b**：仅真终端（`isatty(0)&&isatty(1)` 且 TERM 可编辑）接 `readline.input`，行编辑 + 历史 `~/.kldb_history`（关 auto_history 手动去重、quit/EOF 落盘）+ Tab 补全命令名/别名（`_CmdCompleter`）。管道仍走 raw `_read_line`（255 上限/EOF/不偷 stdin/冻结）。
- **步骤 5a**：`enable [n]`/`disable [n]`（bare=全部、成功静默）、`ignore <n> <count>`（跳过命中仍计数）、`tbreak <spec>`（首次命中即停并删、编号不复用）、`info break`（enabled/disabled、temporary、ignore 剩余、命中数）。`Breakpoint` 增 `enabled`/`ignore`/`temporary`；命中检查跳过禁用、递减 ignore、临时断点命中即删（抽 `dbg_remove_bp`，`d` 复用）。C 原语 `break_enable/disable/ignore/tbreak/info`，v1 后备同步。`test_debug_v2_break.kl`，全量 730/730 + C 16/16。
- **步骤 5c**：查看增强 `info locals`/`info args`（按参数槽分流：`nargs` + 方法 implicit self，值走 `p` 协议）、`info frame`（帧号/函数/位置 + 经 `locals()` 列局部名）、`l <n>`/`l <file>:<n>`（抽 `dbg_list_source_at`，文件按 `/` 后缀解析，bare 不变）、`locals()` 原语（返回 `list[str]`，影子栈护根，供 5e）。C 原语 `info_locals/args/frame`、`list_arg`、`locals`，v1 后备同步。`test_debug_v2_info.kl`/`test_debug_v2_list.kl`，全量 732/732 + C 16/16。`display <expr>` 暂缓。

</details>

<details>
<summary>⏳ 未实施 / 暂缓</summary>

- **5b 条件断点**（暂缓）：`b <spec> if <cond>`，命中时求值条件决定是否停。
- **display `<expr>`**（暂缓）：每次停住自动打印表达式（原属 5c，用户 2026-12-20 决定暂缓）。
- **5d `set`**（暂缓）：关闭 gh-139（独立 `set` + 字面量右值 + 类型校验，`p` 只读）。
- **5e Tab 补全局部名/模块:函数**（暂缓）：依赖 5c `locals()`。
- **步骤 6 协程**（暂缓，用户 2026-12-20 决定）：提示符 G id、`info tasks`、`task <id>`、按 G 断点 + 冻结 lit。已调研：存活 G 在 `sched.all`（`CO_HIDDEN` 不安装），需新增公共枚举 API（如 `kl_g_foreach`）；任务 id 按首次进入调试器顺序分配、经死亡队列剪枝；主 G 提示符保持 `(kldb)` 以兼容现有 lit。
- **步骤 7 脚本/tty**：见 §10.4 / §10.5。
- **P2 输入路径加固**（R2/R3，暂缓跟踪）：交互路径全局 `readline.input` 经 `sys.stdin` BufReader 可能预读偷程序 stdin（R2）、与被调试程序共享全局 `_editor`（R3，历史/补全器/输入区状态互相污染）。修复形态：新增 `kldb.read_byte()` 原语（走 `os.RawReader(0)`，阻塞不让出）+ 实现 `readline.Terminal` 的 `_KldbTerminal`，统一管道/交互输入路径（kldb 自有 Editor 实例，不再经全局 `readline.input`）。
- **P3 A′ 架构决策文档**（暂缓跟踪）：把 A′ 输入架构的设计取舍（P2 修复形态：kldb 自有 `read_byte()` 原语 + `_KldbTerminal` vs readline 暴露 `TtyTerminal` 公共 API 的零 C 改动路线）写成决策文档（docs/），并把结论回填 gh-141。

</details>

---

### 修复方案

<details>
<summary>🛠 实施步骤</summary>

按 `docs/koala_debug.md` §10.5 小步骤推进，每步 `./build-debug.sh` + `./test-debug.sh` + `test_debug_*`（`KOALA_THREADS=1/4`）通过再进下一步，新增 `test/test-run/test_debug_v2_*.kl`，现有 lit 零修改。剩余顺序：7（脚本/tty）；5c 已落地（info locals/args/frame + l 变体 + locals() 原语）；5b 条件断点、5d set（gh-139）、5e 局部名补全、display、6 协程均暂缓（用户 2026-12-20 决定）；P2 输入加固（R2/R3）与 P3 A′ 决策文档列入跟踪。

受影响文件：`include/runtime/debug.h` + `src/runtime/debug.c`（只新增原语/字段，现有逻辑不删）、`libs/koala/kldb/__kldb__.kl`（分发 + 原语声明）、`src/koala.c`（第 7 步 `--debug-cmds`/`--debug-tty`）、`test/test-run/test_debug_v2_*.kl`（新增）。

</details>

<details>
<summary>🧪 验证</summary>

每步全量 lit（当前 730 passed + 1 unsupported / 731，0 失败）+ `ctest -R '^c_'`（16/16）；debug 用例 `KOALA_THREADS=1` 与 `4` 双跑。构建/测试陷阱：shell 30s 硬超时用 `nohup … &` + 轮询；lit site config 在 configure 时 baked `LD_LIBRARY_PATH`/`koala_path`；`ctest` 须在 `build/debug` 下跑；`lit` = `/home/james/.venv/bin/lit`，`lit test -s --filter … -v`。kldb 源码改动后须 `wombat build koala` 重编 `libs/koala/dist/koala/kldb.klc`（lit/`KOALA_PATH` 加载 dist .klc 而非源 .kl）。

</details>

<details>
<summary>🔗 关联</summary>

- [gh-139](issue-gh-139.md)：`set` 写命令（5d 关闭）。
- [gh-142](done/issue-gh-142.md)：readline 行模式退出光标 home（4b 真终端调试时暴露，已修：全屏恢复序列改为 `tty_restore_on_exit()` 按需置位）。
- [gh-143](done/issue-gh-143.md)：等 `dbg.lock` 未进 GC 安全点致多线程提示符 GC 死锁（已修）。
- GitHub: zhuguangxiang/koala-lang#141。

</details>
