# gh-185. Buffer 层尺寸全 int：>2 GiB 增长溢出/buf_reserve 截断可致堆溢出

← 返回 [问题列表](issues.summary.md)

- [ ] 1. **修复**：增长运算提升 int64/size_t + INT32_MAX 显式 panic；`buf_reserve`/`buf_write_nstr`/`escape_nstr` 去除 int 截断
- [ ] 2. **回归**：新增 test_buffer.c（含 fork death test），三套全量回归绿

> 状态说明（2026-12-29）：本单曾随 gh-183/184 批次实施修复并归档，后随 gh-186
> 范围回退整体撤销（代码已回到 HEAD），问题重新开放，GH 已 reopen。下文「修复方案/修复记录/
> 回归验证」仅作历史参考，不代表当前代码状态。

### 详细描述

---

<details>
<summary>📋 现象</summary>

`common/buffer.h` 的 `Buffer.size`/`len` 与 buffer.c 全部增长运算均为 int：

- `expand` 的 `self->len + min`、`grow_size` 的 `size * 2` / `size + (size >> 1)`
  在 ~1.43 GiB 以上 int 溢出（UB）：1.5x 绕成负数后 realloc 巨值失败，
  写入被**静默丢弃**；`len + min` 绕负则 need 失真。
- `buf_reserve(Buffer*, size_t)` 强转 `(int)size`：>2 GiB 请求绕成负数，
  `left < size` 不成立 → 返回**正的 spare**，调用方以为已预留 →
  后续写入**堆溢出**。`fmt.__int__`（format.c `_fmt___int__`）把用户
  int64 直接传进来，路径真实可达。
- `buf_write_nstr(..., int len)` / `escape_nstr(..., int len, ...)`：
  size_t 调用方（如 bytebuf 写入）窄化，>2 GiB 绕负后 `len <= 0` 静默丢数据；
  `buf_write_str` 的 `int len = strlen(s)` 同样窄化。

与 [gh-183](issue-gh-183.md) / [gh-184](issue-gh-184.md) 同族
（尺寸截断），发现于 gh-183 的 `kl_new_bytes` 调用方评估。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```c
BUF(b);
/* 旧代码：(int)截断成负数，reserve 返回正 spare，假装预留成功 */
int spare = buf_reserve(&b, (size_t)INT32_MAX + 1);
/* spare >= 0，但实际一个字节都没预留 */
```

koala 层：bytebuf 累计写入 >2 GiB 触发 expand 的 int 溢出（需大内存/长时间写入）。

</details>

### 修复方案

---

<details>
<summary>✅ 修复记录（2026-12-29）</summary>

- `reserve` 内部参数 int → size_t，入口 `len + size > INT32_MAX` panic
  （"buffer: len %d + %zu bytes exceeds the 2 GiB limit"），先于任何
  realloc；`grow_size`/`expand` 运算提升 int64，新尺寸钳到 INT32_MAX
  （reserve 已保证 need ≤ 上限，钳制不会饿死请求）。
- `buf_reserve` 去除 `(int)size` 强转，>2 GiB 请求显式 panic，
  不再假装预留成功；`fmt.__int__` 路径随之安全。
- `buf_write_nstr` / `escape_nstr` 参数 int → size_t：入口 `len > INT32_MAX`
  panic（兼防 len+1 绕回），负 int 调用方拓宽成巨值后同样落在这里；
  `buf_write_str`/`escape_str` 的 strlen 不再窄化；vfmt 的 `n + 1`
  先转 size_t 再加。bytesobj.c 的 `escape_nstr(base, (int)size, ...)`
  强转一并移除。
- Buffer.size/len 字段保留 int（遍布编译器/运行时，改型波及面大），
  上限语义写入字段注释。
- 测试：`test/test-c/test_buffer.c`（ctest `c_buffer`）：基本写入/fmt/
  reserve spare、1.5x 增长路径；4 个 fork death test（reserve >2 GiB、
  write >2 GiB、负 len 拓宽、len 近上限写入——伪造 Buffer 状态验证
  守卫先于 realloc，不真分配 2 GiB）。
- 回归：lit 745 passed / 4 unsupported / 0 failed（debug/release/asan），
  ctest 19/19/18，libs 编译+测试全绿。

</details>

---

<details>
<summary>🔧 建议修法</summary>

- 保留 int 字段（Buffer 遍布编译器/运行时，字段改型波及面大），
  与 gh-183/184 同策：**INT32_MAX 上限 + 显式 panic**。
- `reserve` 内部参数 int → size_t，入口 `len + size > INT32_MAX` panic；
  `grow_size`/`expand` 运算提升 int64，新尺寸钳到 INT32_MAX。
- `buf_reserve` 去除 `(int)size` 强转；`buf_write_nstr`/`escape_nstr`
  参数 int → size_t（负 int 调用方拓宽成巨值后落在入口 panic）。
- `buf_write_str`/`escape_str` 的 strlen 不再窄化；vfmt 的 `n + 1`
  先转 size_t 再加。

</details>

---

<details>
<summary>🧪 建议新增测试</summary>

- `test/test-c/test_buffer.c`：基本写入/fmt/reserve spare、1.5x 增长路径；
  fork death test：buf_reserve >2 GiB、buf_write_nstr >2 GiB、负 len 拓宽、
  len 近上限时写入（守卫须先于 realloc 触发，用伪造 Buffer 状态，不真分配）。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-183](issue-gh-183.md) / [gh-184](issue-gh-184.md)（均已修复归档）：
  同族尺寸截断，本 issue 发现于 gh-183 调用方评估。

</details>
