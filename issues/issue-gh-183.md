# gh-183. bytes 尺寸 int64→int/uint32 静默截断（≥2 GiB）

← 返回 [问题列表](issues.summary.md)

- [ ] 1. **修复**：`_bytes_init` 校验尺寸上限并 raise 可恢复错误；评估 `kl_new_bytes` 调用方强转
- [ ] 2. **回归**：补边界尺寸测试，三套全量回归绿

> 状态说明（2026-12-29）：本单曾随批次实施修复并关闭 GH，后随 gh-186 范围回退
> 整体撤销（代码已回到 HEAD），GH 已 reopen，待 gh-186 统一实施。

### 详细描述

---

<details>
<summary>📋 现象</summary>

`bytes` 的尺寸在分配路径上被静默截断：`_bytes_init`（bytesobj.c:57）把 int64
尺寸传给 `gc_alloc_bytes(int)`，`bytes->size` 字段又是 uint32；
`kl_new_bytes(uint32_t)` 的调用方强转同样截断。

| 尺寸 n | gc_alloc_bytes 收到 | 结果 |
|---|---|---|
| ≤ 2^31-1 | 原值 | 正常 |
| 2^31 ~ 2^32-1 | 负数 | `panic("gc: negative size")`，安全但报错难懂 |
| ≥ 2^32 | 低 32 位 | 静默截断：分配大小与 size 字段截得一致，不越界，但长度错误 |

`fs.read_all` 默认 cap 16 MiB 远低于截断边界，不受影响；只有显式
`max = -1` 读 ≥2 GiB 文件才会碰到。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```sh
# 需要 >2GiB 内存；也可用稀疏文件 + fs.read_all(path, -1) 触发
koala -e 'let b = bytes(2_147_483_648); print(b.len())'
```

预期得到可恢复报错；实际 `panic("gc: negative size ...")`。

</details>

### 修复方案

---

<details>
<summary>🔧 建议修法</summary>

- `_bytes_init` 校验 `size > INT32_MAX - 1` 时 raise 可恢复错误，消息给出明确上限。
- 长期：`gc_alloc_bytes` / `gc_alloc_block` 参数 int → size_t
  （与 [gh-184](issue-gh-184.md) 同根）。
- 可选：`fs.read_all` 在 `max = -1` 时对 `n > INT32_MAX` 给出清晰 panic
  （"file too large for bytes (>2 GiB), stream it instead"）。

</details>

---

<details>
<summary>🧪 建议新增测试</summary>

- `bytes(2_147_483_648)` 应得到可恢复报错而非 panic/abort。
- 稀疏文件 + `fs.read_all(path, -1)` 的 ≥2 GiB 边界用例（不实际占内存）。

</details>

---

<details>
<summary>🔗 关联</summary>

- [issue-4](done/issue-4.md)：16 MiB 默认 cap 讨论中发现本缺陷。
- [gh-182](done/issue-gh-182.md) / [gh-184](issue-gh-184.md)：同批发现。

</details>
