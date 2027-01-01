# gh-188. wombat: 外部依赖按内容 SHA-256 触发重建（含单包构建）

← 返回 [问题列表](issues.summary.md)

- [ ] 1. 外部依赖 SHA 记录按导入包作用域存放，工作区与单包构建统一走 SHA 跳过
- [ ] 2. `from "..." import ...` 形式纳入依赖扫描
- [ ] 3. 找不到 `.klc` 的 import 不作为重建信号（行扫描误报不再导致每次重建）
- [ ] 4. `reset_sha_caches()` 每次 `build_all` 开头清空进程内 SHA 缓存（含 `rt_sha`）
- [ ] 5. 回归 `libs/koala/wombat/test/test_ext_dep_fingerprint.kl`（5 用例）

> 状态说明（2027-01-01）：本单曾实施并关闭 GH，后随 gh-189 P1-a 暂停整体回退
> （代码已回到 HEAD，wombat/build.kl 不含外部依赖 SHA 功能，回归测试已移除），
> GH 已 reopen。旁路 SHA 记录方案拟由 gh-189（.klc 内建指纹，OPEN）取代，
> 是否仍需独立实施待 gh-189 推进后定。

### 详细描述

---

<details>
<summary>📋 问题背景</summary>

外部（非工作区）依赖的 `.klc` 不在 mtime 级联内：它们不在本次构建中产出，安装或复制会移动其 mtime，因此 mtime 不可靠，需要按内容指纹判断使用方是否重建。

首版记录按 dist 全局命名（`<name>.klc.sha256`），单包构建写入共享 dist 会替未构建的包"背书"，因此曾限制只有工作区构建写记录、单包每次重编译。本轮按用户要求改为单包也走 SHA 检查。

</details>

### 修复方案

---

<details>
<summary>🛠 曾实施（2027-01-01，已回退）</summary>

- `pkg_imports` 扫描 `import "..."` 与 `from "..." import ...` 两种形式（路径均为首个引号字段），按首见顺序去重。
- 记录按导入包作用域：`dist/.wombat/<pkg>.deps/<name>.klc.sha256`（`ext_sha_path`）。单包构建只写自己包的记录，写入共享 dist 也安全，`is_ws` 门槛随之移除。
- `ext_deps_changed`：当前 SHA 与记录不一致或缺记录则重建；找不到 `.klc` 的 import 改为 `continue`——可能是行扫描命中注释/字符串，真正缺失由编译器报错，避免每次重建。
- 构建成功后 `write_ext_dep_shas` 统一落盘；无 `sha256sum`/`shasum` 时回退 mtime 比较（与 `runtime_changed` 一致）。
- `reset_sha_caches()` 在每次 `build_all` 开头清空进程内 SHA 缓存（外部依赖与 `rt_sha`）：磁盘记录不动，最新包仍跳过；一次构建内每个文件仍只哈希一次；同一进程内先重建依赖再建使用方也能拿到新 SHA。
- 回归：`test_ext_dep_fingerprint.kl` 5 用例（按包记录、二次跳过、内容变更+mtime 回拨仍重建、mtime 触碰不重建、注释内 import 不引发每次重建）；wombat 既有 test_build / test_install / test_native_fingerprint / test_options / test_nojit 全过。

</details>

---

<details>
<summary>🔗 关联</summary>

- gh-189（<https://github.com/zhuguangxiang/koala-lang/issues/189>）：.klc 内建依赖指纹，取代本单旁路 SHA 记录。

</details>
