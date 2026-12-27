# gh-175. test-*.sh 吞退出码：lit 有失败时脚本仍返回 0

← 返回 [问题列表](../issues.summary.md)

- [x] 1. **修复三个脚本**：`test-debug.sh` / `test-release.sh` / `test-asan.sh` 构建步骤 `set -euo pipefail` 失败即停；lit-tests 与 koala-c-tests 退出码聚合（lit 失败后 C 单测照跑），末尾 `exit $rc`（✅ 2026-12-27 三脚本落地）
- [x] 2. **验证**：语法检查 + 聚合逻辑失败码传播验证 + 全量 `./test-debug.sh` 回归（✅ 2026-12-27：`bash -n` ×3 通过；等价桩三路径 rc=1/0/1 符合预期；全量 debug 回归 781 发现 / 778 lit / 3 unsupported / 0 失败、ctest 18/18，脚本退出码 0）

---

### 详细描述

---

<details>
<summary>📋 现象</summary>

lit 报 `Failed Tests`（lit 自身退出码非 0）时，`./test-debug.sh` 仍返回 0（2026-12-27 实施中实测）。`test-release.sh` / `test-asan.sh` 同模板同问题。

</details>

---

<details>
<summary>🔍 根因</summary>

失败码传播链只在最后一环（shell 脚本）断掉：

| 环节 | 行为 | 传播 |
|---|---|---|
| lit | 有 FAIL/TIMEOUT 退出非 0 | ✅ |
| `lit-tests` 目标（`test/CMakeLists.txt:41`） | ninja 命令失败 → ninja 失败 | ✅ |
| `cmake --build . --target lit-tests` | 透传 ninja 非 0 | ✅ |
| `test-debug.sh` | 无 `set -e`、不查 `$?`，继续执行后续命令 | ❌ |

bash 脚本退出码 = 最后一条命令的退出码。lit-tests 失败后脚本继续跑 `koala-c-tests`（成功即覆盖退出码），末尾 `echo "Done."` 恒返回 0。中间任何构建步骤（configure/clean/all）失败也同样被吞、照样报 "Done."。

</details>

---

<details>
<summary>🔁 最小复现</summary>

```bash
bash -c 'false; echo "Done."'; echo $?   # 输出 Done. 和 0 —— 与脚本同构
```

仓库内：临时改坏任一 lit 用例的 CHECK 行 → `./test-debug.sh; echo $?` → 日志有 `Failed Tests`，退出码 0。

</details>

---

<details>
<summary>💥 影响</summary>

CI / 后台脚本（`nohup ./test-debug.sh > /tmp/xxx.log`）以退出码判定回归结果时，lit 失败被误判为通过；构建失败也被吞，可能拿旧二进制继续跑测试。

</details>

---

<details>
<summary>🔗 关联（与 #8 / #60 的区别）</summary>

- [#8](issue-8.md) / [#60](issue-60.md)：**koala 运行时进程** panic 退出码为 0（`kl_run_main` 异常路径，`src/runtime/vm.c`），失败被 lit 记为 PASS——"假绿"，方向是运行时 → lit（记录时快照，两单已于 2026-12-27 修复归档）。
- 本单：**bash 脚本**吞掉 lit 的非 0 退出码，lit 已正确报 FAIL——"吞码"，方向是 lit → shell。
- 两者都修好，`./test-debug.sh` 的退出码才真正可信；只修其一仍有漏洞。

</details>

---

### 修复方案

---

<details>
<summary>🛠 修法</summary>

三个脚本统一：

1. 头部加 `set -euo pipefail`：configure / clean / all 等构建步骤失败即停，不再拿旧产物继续跑。
2. 两个测试目标改为聚合退出码（`set -e` 下 `cmd || rc=1` 不会中断）：`rc=0`，`cmake --build . --target lit-tests || rc=1`，`cmake --build . --target koala-c-tests || rc=1`——lit 失败后 C 单测照跑，两套结果都完整。
3. 末尾 `exit $rc`，任一测试套失败脚本即非 0。

</details>

---

<details>
<summary>🧪 验证（2026-12-27）</summary>

1. **语法**：`bash -n` 三个脚本均通过。
2. **聚合逻辑等价桩**（`set -euo pipefail` 下）：
   - 失败路径 `false || rc=1; true || rc=1; exit $rc` → rc=1，且后续命令照跑；
   - 全绿路径 `true || rc=1; true || rc=1; exit $rc` → rc=0；
   - 构建失败路径 `set -e; false; echo Done.` → rc=1，未打印 Done（失败即停）。
3. **全量回归**：`source env.sh; ./test-debug.sh`（clean 全量重建）→ lit 781 发现 / 778 通过 / 3 unsupported / 0 失败，ctest 18/18 通过，脚本退出码 0（日志 `/tmp/test-debug-gh175.log`）。

**已知限制**：真实 lit 失败注入实测（临时改坏 CHECK 行验证脚本返回非 0）未执行——涉及临时修改测试文件需单独授权；失败传播由等价桩验证覆盖，lit → ninja → cmake 段传播为既有实测事实。

</details>