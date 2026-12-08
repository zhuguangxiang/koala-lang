# 152. ASan lit 可能静默混载安装库：lit.site.cfg.py 烘焙的 LD_LIBRARY_PATH 失效

← 返回 [问题列表](issues.summary.md)

- [x] 已定位根因并绕过：按 `test-asan.sh` 方式重新 configure `build/asan`，lit 恢复加载 ASan 库
- [ ] 待讨论加固方案：`test/lit.cfg` 运行时前置 `build_root/lib` 到 `LD_LIBRARY_PATH`，或加「实际加载库路径」sanity check

---

### 详细描述

<details>
<summary><b>🔍 现象与根因</b></summary>

- 2026-12-08 验证 issue-151 时，ASan lit 下 `test_ut_dict_compact.kl` 报
  `kl_call_slot: Assertion 'tp' failed`（eval.c:358），并伴随 ASan 警告
  `ignoring requested __asan_handle_no_return ... size: 14TB`；
  同一二进制在 shell 里直接跑（`source env.sh` + `LD_LIBRARY_PATH=build/asan/lib`）
  3/3 通过。
- 根因：`build/asan/test/lit.site.cfg.py` 烘焙的 `LD_LIBRARY_PATH` 只有
  `test/test_pkg:~/.local/lib`，**缺 `build/asan/lib`**（该目录某次 configure
  未按 `test-asan.sh` 先 export）。`LD_LIBRARY_PATH` 优先于 RUNPATH，
  于是 ASan 插桩的 `koala` 可执行文件混载了 `~/.local/lib` 里**非 ASan 的
  安装版 libkoala.so**（当天 install-debug 产物），产生假断言/假警告。
- `ldd` 实证：lit 环境下 `libkoala.so => ~/.local/lib/libkoala.so`；
  正确环境下 `=> build/asan/lib/libkoala.so`。
- 危害：sanitizer 覆盖**静默失效**——混载时 691 个用例照常「通过」，
  但跑的并非 ASan 库；失败也可能是混载假象，浪费排查时间。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```bash
# 在 LD_LIBRARY_PATH 不含 build/asan/lib 的 shell 里 configure：
cd build/asan && cmake -G Ninja ../.. -DCMAKE_BUILD_TYPE=DebugASAN -DSKIP_TESTS=OFF
grep LD_LIBRARY_PATH test/lit.site.cfg.py   # 缺 build/asan/lib
env LD_LIBRARY_PATH="$(grep -oP ... )" ldd bin/koala | grep libkoala
# => ~/.local/lib/libkoala.so（非 ASan 安装库）
```

</details>

---

### 修复方案

<details>
<summary><b>🛠 已做绕过</b></summary>

```bash
cd build/asan
export LD_LIBRARY_PATH="$PWD/lib:$PWD/../../test/test_pkg"
cmake -G Ninja ../.. -DCMAKE_BUILD_TYPE=DebugASAN -DSKIP_TESTS=OFF
```

重新 configure 后 site cfg 含 `build/asan/lib`，ASan lit 692/693、
ctest 11/12，仅剩 issue-147 的两个既有失败。

</details>

<details>
<summary><b>💡 候选加固（待讨论）</b></summary>

- 方案 A：`test/lit.cfg` 在运行时把 `config.build_root + "/lib"` 前置到
  `config.environment["LD_LIBRARY_PATH"]`，不再依赖 configure 时烘焙值
  （`test-debug.sh` / `test-asan.sh` 的注释已说明烘焙机制的脆弱性）。
- 方案 B：lit 启动时跑一次 `ldd koala | grep libkoala`，路径不在
  `build_root/lib` 下就 `lit_config.fatal`，把静默失效变成显式报错。
- 两者可叠加；A 治本、B 兜底。涉及测试基建改动，等用户确认后再实施。

</details>
