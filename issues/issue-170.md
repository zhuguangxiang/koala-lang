# 170. lit 下 printf|env koala 管道偶发饿死调试器 stdin，测试挂起

→ [返回索引](issues.summary.md)

- [x] 复现与取证（挂起进程线程状态、输出截断位置、多组对照实验）
- [x] 规避：`test_debug_co.kl` 改 `env sh -c` 包裹内部管道 + main 有界轮询
- [ ] 根因定位（需 ptrace/perf 权限或插桩构建抓挂起现场）
- [ ] 其余 `test_debug_*` 的喂命令方式是否统一加固，待讨论

---

### 详细描述

<details>
<summary>🔍 现象</summary>

新增 `test_debug_co.kl` 初期用 RUN 形式
`printf '命令' | env KOALA_THREADS=1 koala --debug %s | filecheck %s`，
在 lit 下**偶发挂起**（初期连续 4+ 次超时）：koala 100% CPU 自旋，输出止于
第一个 `(kldb)` 提示符，此后无任何命令回显。推断 stdin 自始 EOF（命令未
送达）→ 断点未设置 → 程序自由运行 → main 的无界 `done` 轮询永久自旋。
挂起与负载正相关：当时 lit 超时后遗留的自旋 koala 孤儿进程越积越多，
挂起率越高；清理后同一 RUN 形式又连续 12/12 通过。

</details>

<details>
<summary>🔍 取证</summary>

- 挂起进程（`KOALA_THREADS=1`）仅 2 线程：主线程 R 态 100% CPU（utime
  持续增长），另一线程 S 态 futex 等待且 utime=0（从未执行）；
- yama ptrace_scope=1 禁止 attach，perf_event_paranoid=4 禁止采样，
  无法取用户态栈；/proc/PID/task/*/syscall 亦无权限；
- 对照实验：手动跑同一管道（含完全复刻 lit 的 env/cwd）13+/13 通过；
  去掉管道中间的 `env`（`printf|koala|filecheck`）lit 下 3/3 通过；
  `env sh -c "printf|koala"` 包裹后 lit 下稳定通过；
- 用 lit TestRunner 直接执行 `printf|env FOO=1 cat|cat` 探针：数据流正常，
  说明 lit 内建 shell 的管道接线本身正确；
- `koalac` 不读 stdin（实测）；`koala` 经 `posix_spawnp` 编译，子进程继承
  stdin 但不消费；lit 对中间命令 stdout 的读取发生在末尾命令 communicate
  返回之后，挂起期间不会抢先读走管道数据。

根因未定位：EOF 推断与「管道数据确实留在管内（lit 事后读到了完整命令）」
的取证互相矛盾，疑似负载相关的时序竞态，需要挂起现场的栈才能定论。

</details>

<details>
<summary>🧪 最小复现</summary>

高负载（多个 CPU 自旋进程）下反复以 lit 运行原 RUN 形式的
`test_debug_co.kl`（历史版本见 git）；或任何「程序自身含无界等待 +
调试器命令经管道喂入」的用例。当前版本已加固，不再挂起。

</details>

---

### 修复方案

<details>
<summary>✅ 已实施（规避）</summary>

`test_debug_co.kl` 两处加固：

1. RUN 改 `env KOALA_THREADS=N sh -c "printf '…' | koala --debug %s" |
   filecheck %s`：内部管道由真实 shell 管理，lit 只见 `sh` 一个子进程；
2. main 的 `done` 轮询加次数上限（200000 次 yield）：命令喂入失败时
   用例快速 FAIL（缺 B-LINE），不再挂死测试套件。

加固后常规 10/10、8 核满载 6/6 通过。

</details>

<details>
<summary>❓ 未实施 / 待讨论</summary>

- 根因定位：申请 ptrace 权限（yama）或用插桩构建（SIGUSR1  dump 栈）
  复现抓现场；
- 其余 8 个 `test_debug_*` 目前都是裸 `printf|koala` 管道且程序无无界
  等待（EOF 时直接跑完退出，最多 FAIL 不会挂起），是否统一改 sh -c 或
  文件重定向喂命令，待讨论；
- lit 超时清理：`timeout N lit` 只杀 lit，koala 孤儿继续自旋加剧负载，
  回归脚本宜清理进程组。

</details>
