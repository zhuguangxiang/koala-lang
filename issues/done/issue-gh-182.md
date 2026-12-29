# gh-182. bytes 大分配触发 GC 时 bytes_mark 断言崩溃（data 尚为 NULL）

← 返回 [问题列表](../issues.summary.md)

- [x] 1. **修复**（2026-12-29，commit `4e765a76`）：`bytes_mark` 对齐 `str_mark` 的 NULL 防护（`if (bs->data) gc_mark(bs->data)`），NULL 直接跳过、release 无 `gc_mark(NULL)` 顾虑；同提交 `_bytes_init` 改 int64 取参 + 负值 raise
- [x] 2. **回归**：新增 `test/test-run/test_bytes_large_alloc_gc.kl`（16 MiB / 16 MiB+1 / 32 MiB + churn + `gc.collect()` + 内容读回），2026-12-29 三套全量回归绿（debug/release/asan lit 各 744 过 / 4 unsupported / 0 失败，ctest 18/18/17）

---

### 详细描述

<details>
<summary>📋 现象（修复前）</summary>

debug 版分配较大的 `bytes` 时进程 abort：

```
koala: src/objects/bytesobj.c:1172: bytes_mark: Assertion `bs->data' failed.
```

2026-12-29 在 issue-4 收尾时由 `test_fs_read_all_exceeds_default_cap`
（`bytes(16_777_217)`）踩中；该测试后改用稀疏文件绕开大分配。

</details>

---

<details>
<summary>🔁 最小复现（修复前崩溃，现已通过）</summary>

```sh
koala -e 'let b = bytes(16_777_217); print(b.len())'
koala -e 'let b = bytes(16_777_216); print(b.len())'
```

两者均崩溃（2026-12-29 debug 版实测）。**与 2^24 边界无关**：分配越大越容易在
data 分配期间触发 GC，小尺寸也可能撞上，只是概率低。2026-12-29 复核两者均正常返回。

</details>

---

<details>
<summary>🔍 根因</summary>

`_bytes_init`（bytesobj.c:57）与 `kl_new_bytes`（bytesobj.c:1186）都是先构造
对象并 `kl_gc_protect`，再调 `gc_alloc_bytes` 分配 data：

```c
BytesObject *bytes = gc_alloc_obj(bytes);
kl_gc_protect(&bytes);            /* 对象已登记为 GC 根 */
bytes->size = size;
bytes->data = gc_alloc_bytes(size);   /* 大对象路径可能触发 GC */
```

`gc_alloc_bytes` 走 `gc_alloc_block` 大对象路径（`gc_cms.c:600`），期间可能
触发 GC；此时对象已是根但 `data == NULL`，`bytes_mark` 的
`ASSERT(bs->data)` 失败。

`str_mark`（strobj.c:1557）对同样的时序已有防护：

```c
if (s->data) gc_mark(s->data);
```

</details>

---

### 修复方案

<details>
<summary>✅ 实际修法（commit `4e765a76`，2026-12-29）</summary>

采纳最小修复：`bytes_mark`（bytesobj.c:1168）对齐 `str_mark`，data 为 NULL 时
跳过 mark：

```c
static void bytes_mark(Object *self)
{
    BytesObject *bs = (BytesObject *)self;
    ASSERT(bs != empty_bytes);
    if (bs->data) gc_mark(bs->data);
}
```

NULL 直接跳过，release 版不存在 `gc_mark(NULL)` 的静默越界顾虑。未采纳「先分配
data 再挂对象」的备选（改动面大，两处构造都要动）。

同提交顺带：`_bytes_init` 改 `kl_arg_int64` 取参，负尺寸 raise
"bytes size must be non-negative"（尺寸上限截断属 gh-183 范围，不在本单）。

</details>

---

<details>
<summary>🧪 回归验证（2026-12-29）</summary>

- 新增 `test/test-run/test_bytes_large_alloc_gc.kl`：churn 堆后分配
  `bytes(16_777_216)` / `bytes(16_777_217)` / `bytes(33_554_432)`，写首尾字节、
  `gc.collect()` 后读回校验；JIT 与 `KOALA_JIT=0` 均通过。
- 三套全量回归：debug/release/asan lit 各 744 过 / 4 unsupported / 0 失败，
  ctest 18/18/17 全绿。
- issue-4 的 `test_fs_read_all_exceeds_default_cap` 仍用稀疏文件，真实大文件
  读取用例留作可选后续，不属本单。

</details>

---

<details>
<summary>🔗 关联</summary>

- [issue-4](issue-4.md)：16 MiB 默认 cap 收尾时发现本缺陷。
- [gh-183](../issue-gh-183.md) / [gh-184](../issue-gh-184.md)：同批发现的尺寸截断问题（随 gh-186 范围回退，仍开放）。

</details>

---

<details>
<summary>🕐 记录状态</summary>

2026-12-29 立项（issue-4 收尾时发现）。

2026-12-29 commit `4e765a76` 修复（"fix minor bugs for gc of bytes"），当时本详情页未同步、GH 已关但本地仍标待修。

2026-12-29 复核确认已修复：原复现通过、NULL 防护在位；补回归测试并三套全量回归绿，刷新归档。

</details>