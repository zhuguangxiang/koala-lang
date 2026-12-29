# gh-182. bytes 大分配触发 GC 时 bytes_mark 断言崩溃（data 尚为 NULL）

← 返回 [问题列表](issues.summary.md)

- [ ] 1. **修复**：`bytes_mark` 对齐 `str_mark` 的 NULL 防护（或先分配 data 再挂对象），确认 release 版 `gc_mark(NULL)` 行为
- [ ] 2. **回归**：补大 bytes 分配 + GC 测试，三套全量回归绿

### 详细描述

---

<details>
<summary>📋 现象</summary>

debug 版分配较大的 `bytes` 时进程 abort：

```
koala: src/objects/bytesobj.c:1172: bytes_mark: Assertion `bs->data' failed.
```

2026-12-29 在 issue-4 收尾时由 `test_fs_read_all_exceeds_default_cap`
（`bytes(16_777_217)`）踩中；该测试后改用稀疏文件绕开大分配。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```sh
koala -e 'let b = bytes(16_777_217); print(b.len())'
koala -e 'let b = bytes(16_777_216); print(b.len())'
```

两者均崩溃（2026-12-29 debug 版实测）。**与 2^24 边界无关**：分配越大越容易在
data 分配期间触发 GC，小尺寸也可能撞上，只是概率低。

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

### 修复方案

---

<details>
<summary>🔧 建议修法</summary>

- 最小修复：`bytes_mark` 对齐 `str_mark`，data 为 NULL 时跳过 mark。
- 需确认 release 版（无断言）`gc_mark(NULL)` 的行为，排除静默越界。
- 备选：先分配 data、成功后再挂到对象上（改动面更大，两处构造都要动）。

</details>

---

<details>
<summary>🧪 建议新增测试</summary>

- 大 bytes 分配 + GC 回归：`bytes(16_777_216)` / `bytes(16_777_217)` / 32 MiB，
  分配后读写内容并触发 GC，断言不崩溃且内容正确。
- issue-4 的 `test_fs_read_all_exceeds_default_cap` 已用稀疏文件绕开本缺陷，
  修复后可另补真实大文件读取用例。

</details>

---

<details>
<summary>🔗 关联</summary>

- [issue-4](done/issue-4.md)：16 MiB 默认 cap 收尾时发现本缺陷。
- [gh-183](issue-gh-183.md) / [gh-184](issue-gh-184.md)：同批发现的尺寸截断问题。

</details>
