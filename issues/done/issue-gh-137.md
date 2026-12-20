# gh-137. build-debug 后 native 每次全量重建：版本横幅 __DATE__/__TIME__ 破坏 libkoala.so 可复现

← 返回 [问题索引](issues.summary.md)

- [x] 根因定位：`args.c` 版本横幅 `__DATE__`/`__TIME__`，touch 零改动重编实证 sha 变化
- [x] 修复：`args.c` 横幅去掉时间戳，保留 `koala <ver> (build: N)`；`koalac.c` 不影响 lib sha，保留
- [x] 验证：两次干净重编字节一致；二次 install 后 `wombat build koala` 14/14 ⏭；三套回归
- [x] 关单归档

---

### 详细描述

<details>
<summary>🔍 现象</summary>

gh-136 落地 content-sha256 指纹后，**零源码改动**跑 `./build-debug.sh` + `./install-debug.sh`，`wombat build koala` 仍触发全部 14 个 native 重建。指纹机制本身工作正常——是 libkoala.so 的内容每次干净重编真的不同。

</details>

<details>
<summary>🧬 根因</summary>

`src/runtime/args.c` 的 `version()` 用 `__DATE__` / `__TIME__`：

```c
printf("koala %s (build: %d) (%s, %s)\n", KOALA_VERSION_STRING, KOALA_BUILD_NUMBER, __DATE__,
       __TIME__);
```

两个宏展开为**编译时刻**的字符串字面量嵌进 libkoala.so。`build-debug.sh` 每次 `clean + all` 全量重编 → `args.c` 必然重编 → 时间戳必新 → 内容必变 → sha 必变 → 指纹**正确触发**重建。

`KOALA_BUILD_NUMBER` = `git rev-list --count HEAD`（CMakeLists.txt:45-51），无新提交时稳定，非元凶；提交新改动后 +1 触发一次重建属合理（源码状态确实变了）。

</details>

<details>
<summary>🧪 实证</summary>

| 步骤 | libkoala.so sha256 |
|---|---|
| touch 前（= 已安装 = dist 记录值） | `cc93ba3c…` |
| `touch src/runtime/args.c`（git diff 为空）+ ninja | `975280cd…` |

唯一差异：内嵌时间串 `15:02:27` → `15:05:22`。源码零改动，内容 sha 已变。

</details>

<details>
<summary>💥 影响</summary>

- 日常开发每次 `build-debug + install-debug` 后 14 个 native 全量重编（~14 次 gcc），gh-136 的「内容未变不重建」收益被时间戳完全抵消。
- 任何依赖 libkoala.so 内容可复现的场景（缓存、分发校验）同样失效。

</details>

---

### 修复方案

<details>
<summary>✅ 已实施</summary>

方案 A（用户确认）：`args.c` 横幅去掉 `__DATE__`/`__TIME__`，保留 `koala %s (build: %d)`，附注释说明原因（issue-gh-137）。git build 号已能标识源码状态。

`koalac.c` 的同款横幅**保留**：koalac 是独立可执行文件，其时间戳不进 libkoala.so，不影响指纹。

</details>

<details>
<summary>🧪 验证</summary>

全部通过（2026-12-20）：

1. **字节可复现**：两次 `./build-debug.sh` 干净重编（零改动），libkoala.so sha256 均为 `7e52929e…791f`。
2. **首次 install**：lib 内容变化（去时间戳）→ 14 个 native 重建一次，记录写入 `7e52929e…`，与安装库一致。
3. **二次 install**（零改动，用户原场景）：`wombat build koala` **0 次 cc 调用，14/14 ⏭ Up to date**。
4. `koala --version` → `koala 0.545.0 (build: 551)`，无日期时间。
5. 回归：debug / release / asan lit 各 **722/722**，C **16/16/15**。

</details>

<details>
<summary>⚠️ 已知限制</summary>

- `koala --version` 不再显示构建时刻；需要区分同一 build 号的不同本地构建时，看文件 mtime 或自行记录。
- 可复现性以「同机、同编译器、同构建路径」为前提；换编译器版本/路径仍会改变内容（合理）。

</details>
