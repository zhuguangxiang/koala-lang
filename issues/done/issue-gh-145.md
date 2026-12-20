# gh-145. std/os native 类默认打印无信息：RawReader/RawWriter/Process 增加 native fmt

← [返回索引](../issues.summary.md)

- [x] 方案确认：方案 1（给三个 native 类挂自定义 fmt，用户确认）
- [x] 实现：os.c 三个 fmt + methdefs 注册，raw.kl/process.kl 声明同步
- [x] 更新 `test_misc_4.kl` CHECK + 新增 `test_os_fmt.kl`
- [x] 全量回归（debug / asan / 全量库）
- [x] 关单归档

---

### 详细描述

---

<details>
<summary>🐞 现象</summary>

gh-144 之后，`print(sys.stdin)` 的 `inner` 仍是地址格式：

```text
std/io.BufReader{inner: <std/os.RawReader object at 0x...>, buf: b"..." (8192 bytes), start: 0, end: 0}
```

</details>

<details>
<summary>🔍 根因</summary>

`RawReader`/`RawWriter`/`Process` 是纯 native 类：`.kl` 侧只有 `@native` 方法声明，状态（`fd`/`closed`、`pid`/`exited`/三个流）在 C 结构体 `RawObject`/`Process` 里，`tp->fields` 为空，gh-144 的默认字段展开 fmt 按设计回退为 `<module.Name object at %p>`。

</details>

---

### 修复方案

---

<details>
<summary>🛠 方案 1：native fmt（已确认）</summary>

- `src/modules/os.c`：
  - `raw_fmt_write` 共享助手 + `raw_reader_fmt`/`raw_writer_fmt`：输出 `std/os.RawReader{fd: N, closed: true|false}`（模块前缀取自 `tp->module`，与 gh-144 约定一致）；
  - `process_fmt`：输出 `std/os.Process{pid: N, exited: bool[, exit_status: N], stdin: ..., stdout: ..., stderr: ...}`，三个流各走自己的 fmt；`exit_status` 仅在已退出时显示（运行中恒 0 会误导）；**只读缓存状态**，不调 `update_process_status`（fmt 不得有 waitpid 副作用）；
  - 三个 `methdefs` 表注册 `{ "fmt", ... }`，新增 `#include "modobj.h"`。
- `libs/std/os/raw.kl`、`libs/std/os/process.kl`：按 collections 约定补 `@native pub func fmt(f Formatter) {}` 声明。
- 测试：`test_misc_4.kl` 的 `sys.stdin` CHECK 改为 `inner: std/os.RawReader{fd: 0, closed: false}`；新增 `test_os_fmt.kl`（pipe 两端开/关状态、运行中/communicate 后的 Process、DEVNULL 的 fd -1 关闭端）。
- 插曲：新测试初版用顶层元组解构 `let (r, w) = os.pipe()!` 报 `expected an identifier`——顶层解构是 issue-108 第 2 项已知延后功能（函数体内可用），改用元组下标访问，不另开 issue。

</details>

<details>
<summary>✅ 验证</summary>

- `./build-debug.sh` + `./install-debug.sh`：176/176 目标，std/koala 包重装
- `./test-debug.sh`：**735 过 / 1 unsupported**（736 发现），C 16/16
- `./test-asan.sh`：**735 过 / 1 unsupported**，C 15/15（泄漏检查开）
- `./build-std-koala-examples.sh`：全部套件 0 failed，示例 5/5，3 包
- 实测：`print(sys.stdin)` → `std/io.BufReader{inner: std/os.RawReader{fd: 0, closed: false}, ...}`；`test_os_fmt.kl` 单跑 + filecheck OK

</details>
