# 179. str view 传给 native fs 函数泄漏尾部：Path.parent() 令 mkdir/is_dir/copy 错乱

→ [返回索引](../issues.summary.md)

- [x] 已修复并关闭（2026-12-20，方案 D：`kl_str_cstr` 视图按需物化 + str 缓存 `cstr`、`str_free` 释放；kl_arg_str 调用点零改动）；debug/release/ASan 719/719、test_install 6/6、install 幂等通过

> 来源：`wombat install` 子命令开发（install.kl 用 `fs.mkdir(fs.Path(dst).parent().to_str())` 建目标目录后 `fs.copy` 失败）

---

### 详细描述

<details>
<summary><b>1️⃣ 现象</b></summary>

内容完全相等的两个 str（`==` 为 true、字节相等），传给 native fs 函数结果不同：字面量/拼接串正常，`str.view()` 产生的视图串异常。`fs.is_dir` 返回 false、`fs.stat` 返回 nil（errno 2 ENOENT）、`fs.mkdir` 会把视图尾部泄漏的内容一起当成路径建目录、`fs.copy` 因目标已被建成目录而失败。

</details>

<details>
<summary><b>2️⃣ 最小复现</b></summary>

```koala
import "std/fs"

let d = "/tmp/probe/toolchain/lib"
print(fs.mkdir(d))                    // true，目录已建好

let dst = d + "/x.so"
let parent = fs.Path(dst).parent().to_str()
print(parent == d)                    // true（内容相等）
print(fs.is_dir(parent))              // false ← 应为 true
print(fs.is_dir(parent + ""))         // true（拼接物化后正常）
print(fs.stat(parent))                // nil，errno 2

fs.mkdir(parent)                      // 实际建出名为 ".../lib/x.so" 的目录！
// 随后 fs.copy(src, dst) 失败：dst 已是目录
```

实测输出（/tmp/probe_install3.kl）：`is_dir Path: false / is_dir str: false / is_dir concat: true / is_dir literal: true / bytes eq: true`。

</details>

<details>
<summary><b>3️⃣ 根因</b></summary>

- `_str_getslice` 的 step==1 快路径（`src/objects/strobj.c:1368` 附近）返回**共享存储的视图**：`data` 指向原串缓冲，`start/end` 是偏移，缓冲在 `end` 处**没有 NUL 终止**。
- `STR_BUF(ob)` 定义为 `data + start`（`include/runtime/object.h:437`），`kl_arg_str`（object.h:688）直接返回它。
- `src/modules/fs.c` 的 native 函数（约 20 处调用点）把 `kl_arg_str` 结果当 NUL 终止 C 串直接交给 POSIX（stat/mkdir/copy/opendir…），于是视图尾部之后的原串内容全部泄漏进路径。
- `fs.Path.parent()`（`libs/std/fs/path.kl:83`）用 `path.view(0, last_slash)` 实现，因此**任何对 `Path.parent().to_str()` 的 native fs 调用都中招**：native 看到的路径是完整的原路径（含文件名）。

</details>

<details>
<summary><b>4️⃣ 影响范围</b></summary>

- 新增 `libs/koala/wombat/install.kl`：`fs.mkdir(parent_view)` 建出以文件名命名的目录，随后 `fs.copy` 失败；`test_install.kl` 6 例中 4 例失败（copies_artifacts / up_to_date / older_refresh / single_package），日志 /tmp/wombat_test.log。
- 所有把 str 视图传给「以 `kl_arg_str` 取 C 串」的 native 函数的代码路径：fs 模块全部路径类 API（open/mkdir/is_dir/is_file/stat/copy/remove/list_dir/set_times…），其他模块待排查。
- 既有代码未大面积中招的原因：`os.system("mkdir -p " + parent)` 这类拼接会物化新串（build.kl 正是如此），掩盖了问题。

</details>

---

### 修复方案

<details>
<summary><b>🛠 方向（已定案：方案 D，见下）</b></summary>

- A（推荐）：运行时提供保证 NUL 终止的取串助手（如 `kl_arg_cstr`）：`STR_BUF(o)[STR_LEN(o)] == '\0'` 时直接复用，否则物化一份临时 C 串；fs.c（及其他用 `kl_arg_str` 当 C 串的模块）迁移到该助手。保留视图零拷贝语义，只在跨界时按需物化。
- B：native 各调用点改为长度感知（strndup 到栈/临时缓冲），改动面大但语义最明确。
- C：`str.view()` 改为物化拷贝——最简单但牺牲零拷贝设计，不建议。
- 临时规避（install.kl 侧）：parent 串拼接 `+ ""` 物化后再传 native；治标不治本，等根因修复后移除。

</details>

<details>
<summary><b>✅ 已实施（2026-12-20，方案 D：视图按需物化 + str 对象缓存）</b></summary>

第一版「长度出参 `kl_arg_str(index, len)` + 边界 `kl_cstr_dup` + 各出口 free」已全绿，
但用户认为改动面太大（约 40 个调用点、dup/free/goto 样板、每个新 native 都要记住契约），
经方案对比（A 切片即拷贝 / B 调用级 arena / C GC 字节块缓存 / D malloc 缓存）后选定 D，
native 调用点全部回退到原来的简单写法：

- `include/runtime/object.h`：
  - `StringObject` 新增 `char *cstr` 字段（懒物化的 NUL 终止副本，初始 NULL）；
  - 新增 `kl_str_cstr(o)`：`STR_BUF(o)[STR_LEN(o)] == '\0'` 时零拷贝直接返回
    （owner 与恰好止于 NUL 的视图），否则调 `kl_str_cstr_slow(o)`；
  - `kl_arg_str(index)` 恢复单参，宏体仅 `STR_BUF(o)` → `kl_str_cstr(o)` 一处，
    返回保证 NUL 终止的 C 串，**所有 kl_arg_str 调用点零改动**、无需 free；
  - 删除 `kl_cstr_dup`；owner 缓冲 `size + 1` 字节、`data[size] == '\0'` 写为永久不变量。
- `src/objects/strobj.c`：
  - `kl_str_cstr_slow`：malloc(len+1) + memcpy + 补 NUL（照 `offsets` 先例，不触发 GC），
    `__atomic_compare_exchange_n` 发布到 `cstr`，竞争失败方 free 自己的副本改用胜出者；
  - `str_free` 增加 `if (s->cstr) free(s->cstr);`（GC 回收与 gc_fini 都会调 `_free`，
    已核实 gc.c:374/1113）；
  - split/rsplit 等其余代码保持 HEAD 原样。
- native 侧仅改「不走 kl_arg_str、直接拿 STR_BUF 当 C 串」的三处：
  `fs.c` `_arg_path_str` 两个分支改 `kl_str_cstr`、`os.c` `os.run` argv 逐项
  `kl_str_cstr(ob)`、`modobj.c` 调试 dump 改 `%.*s`。
  `builtin.c`/`format.c`/`socket.c` 与 HEAD 完全一致（零 diff）；
  sqlite3/re/tls 等 shim 本就用 `kl_arg_strobj` + 长度，不受影响。
- 最终 diff：object.h +32、strobj.c +39、fs.c 4 行、os.c 1 行、modobj.c 1 行。
- 关键事实（已核实）：GC 为 mark-sweep 不移动对象、stop-the-world；小对象槽位分配
  memset 清零（gcspan.c:250）、大块 calloc，故 `cstr` 初始 NULL 成立；
  `_new_exc` 对 msg 做 strdup，panic 传缓存指针安全。
- 回归测试：`test/test-ut/test_str_view_native.kl` 6 例（原 5 例 + 新增
  `test_view_cstr_lifetime`：同一视图多次 native 调用行为一致、gc.collect() 后仍有效、
  200 个短命视图物化后随 GC 释放交由 ASan 检查），6/6 通过。
- 验证（2026-12-20 全绿）：`test-debug.sh` / `test-release.sh` / `test-asan.sh`
  lit 均 719/719，C 测试 release 16/16、ASan 15/15（含泄漏检查，验证 cstr 随对象释放）；
  `build-std-koala-examples.sh` 全过；`wombat test koala/wombat` 全过（test_install.kl 6/6）；
  `install-debug.sh` 13 installed / 30 up to date，幂等重跑 `0 installed, 43 up to date`。
- 排查中的一个坑：`build-debug.sh` 不安装，直接跑 `build/debug/bin/koala` 会经
  `LD_LIBRARY_PATH` 加载**旧安装的** `~/.local/lib/libkoala.so`，须先 `install-debug.sh`
  或显式前置 `build/debug/lib`。

</details>

<details>
<summary><b>🧪 回归测试（已新增）</b></summary>

- `test/test-ut/test_str_view_native.kl`（6 例）：`fs.is_dir/fs.stat/fs.mkdir/fs.copy` 等接收 `".../lib/x.so".view(0, n)` 与 `Path.parent().to_str()`，断言与等价字面量行为一致；覆盖「视图尾字节非 NUL」「视图恰为整串」两种情形，另含 os.setenv/getenv/which、split 分隔符视图、缓存生命周期（GC 存活 + 短命视图 ASan 泄漏检查）。
- `libs/koala/wombat/test/test_install.kl` 作为端到端回归：修复后 6/6 通过。

</details>

<details>
<summary><b>🔗 关联</b></summary>

- [#129](../issue-129.md)：同属「静默错乱、易误判为上层 bug」家族；本条是运行时字符串表示与 native 边界约定不一致。
- 发现场景：`wombat install` 子命令（包安装改由 wombat 驱动）开发过程。

</details>
