# gh-136. wombat 以 libkoala.so mtime 作 ABI 信号：干净重链/重装即全量重建 native，内容未变也重建

← [返回问题索引](../issues.summary.md)

- [x] native 重建的运行时 ABI 信号改为内容指纹（SHA-256 sidecar），同内容重装/干净重链不再触发全量重建
- [x] 新增对应测试用例（假工具链 prefix + mtime-only 刷新场景，8 个用例）
- [x] 全量回归：libs 252 全过（build-std-koala-examples.sh，JIT/no-JIT）；debug/release/asan lit 均 722/722，C 16/16/15

---

### 详细描述

---

<details>
<summary>🔍 现象与根因</summary>

`native_inputs`（`libs/koala/wombat/build.kl:723-730`）把
`<prefix>/lib/libkoala.so` 的 **mtime** 当作 ABI 变化信号：

```
// The runtime library is an input too: a native binds to its ABI at
// dlopen time, and a .so carries no version header to compare. ...
// Reinstalling the same toolchain updates the library's mtime and rebuilds
// natives once; unlike .klc (checked by `same_toolchain`), there is no
// cheaper signal.
```

后果：**内容完全相同的 libkoala.so 只要 mtime 变新，全部 native 重建**。
触发路径是日常开发循环本身：

1. `./build-debug.sh` 干净构建必然重链 `libkoala.so`（即使运行时源码零改动）；
2. `./install-debug.sh` 把新 mtime 的库装进 `<prefix>/lib/`；
3. 脚本末尾 `wombat build koala` → 所有 native（含 sqlite3 这种 ~9MB
   amalgamation）全量重编。

与 `.klc` 策略不对称：`.klc` 用 `same_toolchain`（头部打包版本比对，
build.kl:827-829），同版本重装**零重建**；native 没有等价的内容/版本
判定，只有 mtime。

现场证据（2026-12-20）：

```
~/.local/lib/koala-0.545/lib/libkoala.so   mtime 13:49:14（install-debug）
libs/koala/dist/libkoala_base64.so         mtime 13:49:19
libs/koala/dist/libkoala_crypto.so         mtime 13:49:21
libs/koala/dist/libkoala_http.so           mtime 13:49:40
... 全部 native 紧随安装时刻重建
```

（本次安装确有 debug.c 改动，重建合理；问题在于**无改动时同样全量重建**。）

</details>

<details>
<summary>🧪 最小复现</summary>

```bash
./build-debug.sh && ./install-debug.sh   # 第一轮
./build-debug.sh && ./install-debug.sh   # 源码零改动再来一轮
# 第二轮 wombat build koala 输出中所有 native 均为 🚀 Running 而非 ⏭ Up to date
```

等价简化（不跑构建）：

```bash
wombat build koala                 # 确认全部 ⏭
touch ~/.local/lib/koala/lib/libkoala.so
wombat build koala                 # 全部 native 重建，尽管内容一字节未变
```

对照：`touch` koala 可执行文件不会触发任何 `.klc` 重建（same_toolchain）。

</details>

---

### 修复方案

---

<details>
<summary>🛠️ 定案与实施（2026-12-20）</summary>

**定案：A 的 SHA 指纹变体，哈希用外部 `sha256sum`（用户两轮选定）**

- 指纹文件：`<dist>/.wombat/libkoala.so.sha256`，**每个 dist 一份**，
  文件名即内容所属的库（内容为 libkoala.so 字节的 SHA-256 hex）；
  初版为每 native 一份 `lib<name>.so.sha256`，用户指出文件名应与
  sha 对应的文件一致；核实单包构建默认输出到包自己的 dist，
  默认流程不存在「部分构建刷新共享记录」，遂合并为每 dist 一份；
- 写入规则：记录声称「该 dist 全部 native 都 against 此 sha 构建」，
  只在覆盖了整个 dist 的成功构建后写——工作区全量构建，或单包
  构建进自己的默认 dist；单包用 `-o` 指向外部 dist 时不写
  （那里有它没构建的 native，刷新记录会令其漏重建）；
- 放 dist 内：随产物迁移、`wombat clean` 连带清理、无全局状态；
  `install.kl` 的 walk 收集跳过点开头条目，`.wombat/` 不进安装树；
- SHA-256 用外部命令：`sha256sum`（coreutils）优先，回退
  `shasum -a 256`（macOS）；两者皆无 → 回退旧 mtime 语义（安全侧）；
  每进程缓存一次（tc_prefix 同款模式）；
- 判定：记录缺失 → 重建；当前 libkoala sha256 ≠ 记录 → 重建；
  相等 → rt 不再是 mtime 输入，其余输入照旧；`force` 语义不变。

**实施**

- `libs/koala/wombat/build.kl`：新增 `runtime_sha` / `runtime_sha_path` /
  `runtime_changed` / `write_runtime_sha`；`native_inputs` 移除 rt；
  两处 up_to_date 判定追加 `!runtime_changed(spec)`；
  `build_workspace` 成功收尾时 `write_runtime_sha(ws, output_dir)`
  （含覆盖范围守卫，内容未变不重写）；
- `libs/koala/wombat/install.kl`：walk 收集跳过 `.` 开头及含 `/.` 的条目；
- `libs/koala/wombat/test/test_native_fingerprint.kl`（新增，8 用例）：
  假工具链 prefix（复制 koala/koalac/libkoala.so，PATH 前置其 bin/），
  fixture 单包 fp + 微型 native；覆盖首建写指纹、二次构建 ⏭、
  **mtime-only touch 仍 ⏭（修复前必失败）**、记录篡改/缺失 → 重建、
  force 重建、`-o` 外部 dist 不写记录、install 不装 `.wombat/`；
- `tools/wombat-manual.md`：§4.2 增量行为、§4.3 隐藏条目不安装。

**验证**

- wombat 包测试全过（含新指纹测试 8/8）；
- 真实环境：新代码首跑 14 个 native 迁移性重建并写 dist 记录；
  `touch ~/.local/lib/koala/lib/libkoala.so` 后再跑
  `wombat build koala` → **14/14 ⏭ Up to date，0 重建**
  （修复前同操作全量重建）；记录值与安装库 sha256 逐字节一致；
- 全量回归（2026-12-20）：build-std-koala-examples.sh 252 全过
  （std/koala/demo，JIT 与 no-JIT）；debug/release/asan lit 均 722/722，
  C 测试 16/16/15。

</details>

<details>
<summary>🗂️ 候选方案存档（B/C 未采用）</summary>

**B ELF GNU build-id 比对**

- 解析 libkoala.so 的 `.note.gnu.build-id`；同一制品重装 → id 相同零重建；
  但干净重链即使源码未变 id 也变 → 仍会误重建，弱于 A。

**C 版本符号（.klc 同款）**

- libkoala 嵌入版本符号，wombat 比版本；同版本重装/重链零重建；
  但**漏掉同版本内的 ABI 变化**——正是现注释明确要防的场景，不宜单独采用。

**纯 koala SHA-256（A 的初版，被外部命令方案取代）**

- std 无 hashlib，koala/crypto 是 wombat 自己构建的 native，引入即自举
  循环；曾考虑 wombat 内置 ~120 行纯 koala 实现，用户选定外部
  sha256sum 后不再需要。

</details>