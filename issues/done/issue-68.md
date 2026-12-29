# 68. `BufReader.read_line` 保留 CRLF 中的 `\r`

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复（2026-11-04，commit `3ac4c639`）—— `read_line` 剥掉 `\n` 结尾行的 CRLF `\r`，返回计数不含被剥的 `\r`
- [x] `Lines` 与 `read_line` 行为一致：都只剥 `\n` 结尾行的 `\r`，EOF 截尾行都保留末尾 `\r`
- [x] redis 手工 `remove_suffix("\r")` 绕过已随同提交删除
- [x] 回归：`libs/std/test/test_read_line_byte.kl`（strips_cr / keeps_cr_at_eof / 空 CRLF 行等），2026-12-29 复核 11/11 通过
- [x] 已拍板（2026-12-29）：`docs/std_io_api.md` 的 `read_line` 条目与实现不一致，**本次不处理**

> 来源：`docs/Koala_TODO.md` §52（2026-11-03，to decide）；次日即由 `3ac4c639` 修复，本页 2026-12-29 刷新归档。

---

### 详细描述

<details>
<summary><b>🔍 原始现象（修复前）</b></summary>

`read_line`（`libs/std/io/bufio.kl`）就是 `read_until(out, '\n')`：`\n` 被消费且不 append，但它前面的 `\r` 被保留，所以 `"a\r\nb"` 读出 `"a\r"`。

`Lines` 两个都剥（`libs/std/io/splitter.kl`），于是**行迭代与 `read_line` 行为不一致**；每个 CRLF 协议都得手工剥（`koala/redis/protocol.kl` 做 `line.to_str().remove_suffix("\r")`）。

</details>

<details>
<summary><b>🌍 其它语言的对照</b></summary>

- **丢 `\n` 的调用也丢 `\r`**：Go `bufio.Reader.ReadLine` 与 `Scanner`、Java `BufferedReader.readLine`、C# `StreamReader.ReadLine`、Rust `lines()`。
- **保留 `\n` 的调用保留 `\r`**：Go `ReadString('\n')`、Rust `read_line`、Python 二进制 `readline`。

修复前 Koala 的 `read_line` 卡在**两者之间**；修复后归入「丢 `\n` 也丢 `\r`」阵营，但 EOF 截尾行保留 `\r`（见最终语义）。

</details>

---

### 修复方案

<details>
<summary><b>✅ 最终采纳方案（commit `3ac4c639`，2026-11-04）</b></summary>

**语义**（与原方案的出入均已拍板）：

- `\n` 结尾的行：消费 `\n` 并剥掉紧邻其前的 `\r`，返回计数不含被剥的 `\r`；
- **EOF 截尾行（无 `\n`）保留末尾 `\r`** —— 原方案主张丢弃（同 Go Scanner），实际拍板保留，`test_read_line_keeps_cr_at_eof` 钉住；
- **孤立 `\r` 不算行尾**（原未决点，commit 标题 "not `\r`"）；
- 行内 `\r` 保留；`read_until`、`Lines`、`Splitter` 不改，原始字节仍可经 `read_until(out, '\n')` 取得（「保留行尾符的变体」无需新增）。

**实现**（`libs/std/io/bufio.kl:217`，比原方案简单）：

```
let n = read_until(out, '\n')
if n <= 0 { return n }
if out[out.len() - 1] != '\r' { return n }
out.pop()
return n - 1
```

不需要原方案的「暂扣 `\r` 标志」跨 chunk 方案：`\r` 进的是调用方 `out`（Buffer）而非读缓冲区，capacity-1 死锁的顾虑不适用。

**`Lines` 同步**（`splitter.kl`）：`cr` 标志仅在找到 `\n` 时置位，EOF 截尾行 `cr = false`，与 `read_line` 一致。

**连带**：redis `protocol.kl` 删除 `remove_suffix("\r")`；`bufio.kl` 的 doc 注释已更新。

</details>

<details>
<summary><b>🧪 验证（2026-12-29 复核）</b></summary>

- `libs/std/test/test_read_line_byte.kl` 11/11 通过（`koala --test`），覆盖 CRLF 剥离、EOF `\r` 保留、空 CRLF 行等；
- `bufio.kl` 实现、`Lines` 的 `cr` 标志、redis 绕过删除均已逐项核实。

</details>

<details>
<summary><b>⚠️ 已知遗留（已拍板不处理）</b></summary>

`docs/std_io_api.md` 的 `read_line` 条目（466–467 行）仍写 "a trailing '\r' is NOT stripped (use Lines for that)"，与实际行为相反；`_buf` 参数名也与实现的 `out` 不一致。**2026-12-29 用户裁定：本次不处理**。

</details>

<details>
<summary><b>🕐 记录状态</b></summary>

2026-11-03 记录于 TODO §52（to decide）。

2026-11-04 commit `3ac4c639` 修复并拍板语义（trim `\n` and `\r\n`, not `\r`），redis 绕过同批删除；当时本详情页未同步。

2026-12-29 复核确认已修复、测试 11/11；刷新为最终方案并归档，关闭 GitHub #45；`std_io_api.md` 不一致裁定不处理。

</details>