# 4. `fs.read_str` 默认 `max = 65_536`

← 返回 [问题列表](../issues.summary.md)

- [x] 已修复归档（2026-12-29）：确认行为是**超限在分配前 panic，不是截断**；经讨论采用方案 C，默认 cap 64 KiB → **16 MiB**（`16_777_216`），`max` 保留为显式保护参数（`-1` 不限）；正/负例回归入库，三套全量回归绿

---

### 详细描述

<details>
<summary>📋 现象</summary>

读大文件（如 `src/parser/koala.y`，93,748 B）需显式传 `max`，否则报错。
2026-12-29 实测确认：`read_all` 先 `size(path)` stat，`n > max` 时**在分配前
panic**（不是截断），消息自带出路：
`"exceeds cap 65536 (pass a larger max, or -1 for unlimited)"`。

原 64 KiB 默认值面向嵌入式目标，但库内读「任意用户文件」的调用方
（readline/zipfile/tarfile/gzip 等 10 处）全被迫显式传 `-1` 或 `1_000_000`；
`examples/csv2lines.kl` 用默认值，用户 CSV 超 64K 即 panic。

</details>

---

### 修复方案

<details>
<summary>🔧 讨论与决策</summary>

三个方向：A 保持 64 KiB（安全默认，按「确认行为」结案）；B 默认改 `-1`
（对齐 Python/Go 直觉）；C 调大默认 cap。**采纳 C**，取值 **16 MiB**：

- cap 是防误读巨大文件（几百 MB/GB）的粗护栏，8/16 MiB 对该目的等效，
  差别只在 8–16 MiB 区间的文件；
- 仓库最大真实单文件 `sqlite3.c`（9,582,521 B ≈ 9.14 MiB）恰落在 8–16 区间，
  8 MiB 会误伤，16 MiB 覆盖且有余量；
- 内存按文件实际大小分配，cap 只是上限：`read_all` 峰值 ≤16 MiB，
  `read_str` 峰值 ≈ 2× 文件大小（bytes 缓冲 + `to_str` 拷贝），最坏 ~32 MiB，
  已写入 `read_str` doc comment；
- 内存受限目标应显式传小 `max`，已写入 doc comment；
- 16 MiB 远低于分配路径 int 截断边界（2^31），数值类型安全。

</details>

<details>
<summary>🔧 已实施</summary>

- `libs/std/fs/__fs__.kl`：`read_all`/`read_str` 默认 `65_536` → `16_777_216`，
  doc comment 同步（16 MiB 粗护栏 + 嵌入式显式小 max + read_str 峰值内存说明）。
- `libs/std/test/test_fs_rw.kl`：新增 `test_fs_read_all_default_cap`
  （100,000 B 超旧 64 KiB 默认，默认参数可读）与
  `@should_panic test_fs_read_all_exceeds_default_cap`
  （16_777_217 B 必须 panic；用 `File.truncate` 造稀疏文件，内存/磁盘零开销，
  绕开 gh-182 的大分配缺陷）。
- 文档：`kl-doc.py` 重生成 `docs/std_fs_api.md`；`tools/playground/html/std_fs.html`
  手工同步 `read_all`/`read_str` 两条目（避免全量 HTML 再生成的无关 churn）。

</details>

<details>
<summary>🧪 验证</summary>

- `koala --test libs/std/test/test_fs_rw.kl`：5/5 通过（0.8 ms）。
- `koala -e 'fs.read_str("src/parser/koala.y").len()'` 默认参数返回 93748。
- 三套全量回归：lit 743 过 / 4 unsupported / 0 失败（debug/release/asan），
  ctest 18/18/17；`build-std-koala-examples.sh` 全绿。

</details>

<details>
<summary>🔗 关联</summary>

收尾过程中发现并另立三单跟踪（均与本修复无关的既有缺陷）：

- [gh-182](../issue-gh-182.md)：bytes 大分配触发 GC 时 bytes_mark 断言崩溃；
- [gh-183](../issue-gh-183.md)：bytes 尺寸 int64→int/uint32 静默截断（≥2 GiB）；
- [gh-184](../issue-gh-184.md)：new_nstr 的 (int)len+1 截断可致堆溢出。

</details>
