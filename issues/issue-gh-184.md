# gh-184. new_nstr 的 (int)len+1 截断可致堆溢出（len≥2^31）

← 返回 [问题列表](issues.summary.md)

- [ ] 1. **修复**：`new_nstr` 入口校验 `len >= INT32_MAX` 时 panic；评估 gc 接口尺寸参数 size_t 化
- [ ] 2. **回归**：补边界长度 C 单测，三套全量回归绿

> 状态说明（2026-12-29）：本单曾随批次实施修复并关闭 GH，后随 gh-186 范围回退
> 整体撤销（代码已回到 HEAD），GH 已 reopen，待 gh-186 统一实施。

### 详细描述

---

<details>
<summary>📋 现象</summary>

`new_nstr`（strobj.c:1820 附近）按 `(int)len + 1` 分配，却按完整的
`size_t len` 拷贝：

```c
data = gc_alloc_bytes((int)len + 1);
memcpy(data, s, len);
```

- len ∈ [2^31-1, 2^32-2]：分配尺寸为负 → `panic("gc: negative size")`，安全但难懂。
- len == 2^32-1：`(int)len == -1`，+1 后为 0，`gc_alloc_block` 把 0 当 16 →
  只分配 16 字节，随后 memcpy ~4 GiB，**堆溢出**。
- len ≥ 2^32：分配截断后的小块，memcpy 按完整 len 拷贝，**堆溢出**。

`gc_alloc_perm_bytes((int)len + 1)` 分支同样受影响。

</details>

---

<details>
<summary>📌 影响范围</summary>

`fs.read_str` 路径不受影响：`to_str` 传入的是 uint32 的 bytes size，≥2^31 的
bytes 在分配阶段已 panic（见 [gh-183](issue-gh-183.md)）。风险在其它 str 构造
路径：大字符串拼接、`repair_utf8` 之后的长度、`kl_new_fmt_str` 超长格式化等。

</details>

---

<details>
<summary>🔁 最小复现</summary>

需要 ≥4 GiB 输入，常规环境难以直接触发；建议先用 C 单测直接调 `kl_new_nstr`
传边界 len（配合小拷贝/mock），或 code review 确认。

</details>

### 修复方案

---

<details>
<summary>🔧 建议修法</summary>

- `new_nstr` 入口校验 `len >= INT32_MAX` 时 panic（明确消息）。
- 长期：gc 分配接口尺寸参数 int → size_t（与 [gh-183](issue-gh-183.md) 同根）。

</details>

---

<details>
<summary>🧪 建议新增测试</summary>

- C 单测：`kl_new_nstr` 边界长度（INT32_MAX-1 / INT32_MAX / 2^32-1）应 panic
  而非越界。

</details>

---

<details>
<summary>🔗 关联</summary>

- [issue-4](done/issue-4.md)：16 MiB 默认 cap 讨论中发现本缺陷。
- [gh-182](done/issue-gh-182.md) / [gh-183](issue-gh-183.md)：同批发现。

</details>
