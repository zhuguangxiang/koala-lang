# Koala 包依赖指纹设计（gh-189）

状态：设计已确认，分期实施中。取代 gh-188 的 wombat 旁路 SHA 记录方案。

## 1. 背景与目标

gh-188 让 wombat 在 `dist/.wombat/<pkg>.deps/<name>.klc.sha256` 下为每个包的外部依赖
另存 SHA-256 记录，构建前比对决定是否重建。该方案有四个结构性问题：

1. **依赖列表是猜的**：`pkg_imports` 逐行扫描源码找 `import "` / `from "`，
   会把注释、字符串里的行误判为依赖。
2. **文件路径是猜的**：`klc_search_dirs` 自行模拟编译器的查找顺序，
   两边不一致时会对另一份同名 `.klc` 算 SHA。
3. **记录与产物分离**：`.klc` 被安装或复制后记录不跟随，clean 也要单独处理。
4. **运行时无法校验**：依赖升级后，旧 `.klc` 在运行时不会报版本不匹配。

目标：依赖关系由**编译器**写进 `.klc` 本身，同一份数据支撑三个环节：

| 阶段 | 谁检查 | 检查什么 |
|---|---|---|
| 构建前 | wombat | 使用方记录的依赖哈希 vs 当前依赖 `self_hash`；源码是否变化 |
| 编译中 | koala -c | 各依赖之间记录的哈希是否一致（菱形依赖） |
| 运行时 | load_module | 同编译中检查，防止部署时混用不同版本 |

## 2. `.klc` 格式变更

### 2.1 文件头：16 字节 → 24 字节

现有文件头（`src/common/klc.c` `write_klc_file`）：

```
偏移 0  magic[4]          "klc\0"
偏移 4  version    u32    工具链版本（KOALA_VERSION，major<<24|minor<<8|patch）
偏移 8  num_rt_consts u16
偏移 10 pkg_path_index u16
偏移 12 endian     u8
偏移 13 padding[3]
```

变更：

```
偏移 16 self_hash  u64    本文件内容指纹（见 2.3）
```

- `format_rev`（占用原 padding[0] 的格式版本字节）**暂缓**（2027-01-01 review
  决定）：padding 保持全 0，`check_header` 暂不启用格式校验。后续若再改布局
  时一并引入。
- 迁移方式：旧 16 字节头文件无法从头部区分，切换时**全量强制重建**
  （`wombat clean` + build，或 force），避免旧产物被新读取器错位解析。
- `version`（工具链版本）语义不变，wombat 的 `klc_version()` / `same_toolchain()`
  读取偏移不变。

### 2.2 依赖段 ITEM_EXT_PKG_DEP：紧随文件头（偏移 24）

放在文件头之后、常量池之前，**定长偏移 + 自描述**，外部工具不需要解析常量池：

```
u16 count
repeat count:
    u16 name_len
    u8  name[name_len]    包路径，如 "std/os"
    u64 hash              编译时该依赖 .klc 的 self_hash
```

- 只记录**直接导入**的包（编译器本次实际加载的），不含传递依赖；
  传递一致性由第 4 节的编译中检查覆盖。
- 按包名排序写出，保证可复现。
- 与现有 `ITEM_IMPORT`（按符号 `{kind, ns, klass, sym, slot}`，供运行时填槽）
  互不替代：`ITEM_IMPORT` 保持不变，`ITEM_EXT_PKG_DEP` 是新增的按包视图。
  `KlcFile` 增加 `Vector deps`，`ITEM_MAX` 相应调整；由于 ITEM_EXT_PKG_DEP 物理位置
  在头部之后单独读写，不进入 `objs[]` 的常规段循环。

### 2.3 self_hash 计算

- 算法：**FNV-1a 64 位**，C 实现（`src/common/` 新增或并入 klc.c）。
  构建一致性不需要加密强度；不依赖外部 `sha256sum`/`shasum`。
- 范围：第一期**整文件**。在 `write_bytes` 底层边写边累积；写到偏移 16 的
  `self_hash` 字段时按 8 字节 0 参与计算；文件写完后 `fseek(16)` 回填。
- 覆盖依赖段：Y 变化 → X 的依赖段变化 → X 的 self_hash 变化 → X 的使用方
  也重建，级联天然成立。
- 「只哈希接口」见第 8 节 P5，另开 issue。

## 3. 编译器改动

- `include/common/klc.h` / `src/common/klc.c`：
  `KlcFile` 增加 `self_hash`、`format_rev`、依赖列表；新增 `klc_add_ext_pkg_dep()`；
  读写函数与 `check_header` 按第 2 节修改。
- `src/parser/read_klc.c`：加载 `Y.klc` 时读出 `self_hash` 与依赖段，
  挂到 Y 的模块符号上（编译中检查用）。
- `src/parser/write_klc.c`：按本次实际加载的直接依赖写 ITEM_EXT_PKG_DEP。
- 编译中一致性检查见第 4 节。

## 4. 编译中检查（菱形依赖）

场景：X 导入 Y 和 Z，Y 也导入 Z；Z 已更新而 Y 未重编，X 编译时会同时看到
两个不一致的 Z。

规则：加载 `Y.klc` 后，对 Y 依赖段的每项 `{Z, h}`，若本次编译也（将）加载 Z
且 `Z.self_hash != h`，报错：

```
error: 'Y' was compiled against a different 'Z'; rebuild 'Y'
```

- 在编译器内实现，不依赖 wombat：手工 `koala -c` 同样受保护。
- 参考 OCaml 的 "inconsistent assumptions over interface"。

## 5. 运行时检查

- `src/runtime/load_module.c`：模块 X 的依赖 Y 加载完成后，比较 X 依赖段
  记录的哈希与 `Y.self_hash`，不一致报：

```
module 'X' was compiled against a different 'Y'
```

- 默认**报错**，退出码走 `KL_EXIT_INIT_ERROR`（issue-60 的初始化错误路径）。
- 环境变量 `KOALA_DEP_CHECK=warn|off` 可降级为警告或关闭（默认 `error`）。
- 原生 `.so` 不在本机制内，沿用 gh-136 的 `libkoala.so` 指纹。

## 6. wombat 改动：对 gh-188 实现的修改与删除

### 6.1 新的重建判定

```
X.klc 缺失 / 工具链版本不同 / X 源码或清单比 X.klc 新 → 重编
否则遍历 X.klc 的 ITEM_EXT_PKG_DEP：
    定位当前 Y.klc（本次 dist 优先，其次 KOALA_PATH，与编译器一致）
    Y.klc 缺失 → 重编（由编译器报缺依赖错误）
    Y 文件头 self_hash ≠ 记录值 → 重编
全部一致 → 跳过
```

- 新增 `klc_self_hash(path)` / `klc_deps(path)`：`fs.read_bytes` 按固定偏移读，
  写法同现有 `klc_version()`，无需新增 CLI。
- **工作区内部依赖同样改走哈希**：拓扑序保证 Y 先处理；Y 重编后 self_hash
  未变（如仅改注释）则 X 跳过——「提前截断」，mtime 级联做不到。
- 只读几十字节头部，无外部进程、无全文件哈希。

### 6.2 修改 / 删除清单（libs/koala/wombat/build.kl）

| 现有代码 | 处理 |
|---|---|
| `pkg_imports`、`klc_search_dirs`、`find_ext_klc` | 删除（依赖列表与定位改由编译器记录/一致查找） |
| `ext_sha_path`、`ext_sha_paths/values`、`ext_dep_sha` | 删除 |
| `ext_deps_changed`、`write_ext_dep_shas` | 删除，由 6.1 判定替代 |
| `reset_sha_caches` | 只保留 rt_sha 清空，改名 `reset_rt_sha_cache` |
| `file_sha256`、`runtime_sha`、`write_runtime_sha` | 保留（gh-136 原生库指纹仍用） |
| `koala_inputs` | 去掉依赖 `.klc` 的 mtime 输入，仅保留源码与清单 |
| `build_workspace` 跳过条件 | 改调新判定 |
| `test/test_ext_dep_fingerprint.kl` | 改写为 .klc 内记录、提前截断、格式迁移等用例 |
| `test/test_build.kl` 依赖 mtime 级联用例 | 改为按哈希断言 |
| dist 中遗留 `.wombat/*.deps/` | `wombat build` 遇到即删；`wombat clean` 一并清理 |
| gh-188 | 标记「已被 gh-189 取代」，详情页补链接 |

## 7. 前提：编译输出可复现（P0）

整文件哈希要求同样输入编译出的 `.klc` 逐字节相同，否则每次重编 self_hash
都变，级联重建、提前截断失效。验证：同一包编译两次 `cmp`。重点排查：

- `klc.c` 常量池 / hashmap 遍历顺序是否确定；
- 内联、SSA 的遍历顺序是否确定；
- 是否写入时间戳、绝对路径（含 `-o` 输出路径）、指针值。

若不可复现，先修可复现性再动格式。

### P0 验证结果（2027-01-01）

- std/koala 两个工作区全部 40 个包（`std/builtin` 用其
  `koalac --build-stdlib --cgen --write-klc --fusion --tail-call --unroll --rsi`
  专用选项），普通与 `-O` 两种模式，同路径两次编译 `cmp` 均逐字节一致。
- `-o` 输出文件名不嵌入产物；工作目录不嵌入产物。
- **源文件路径按命令行原样嵌入**（常量池中的行号信息文件名）：
  相对路径 `std/os/__os__.kl` 与绝对路径 `/home/.../libs/std/os/__os__.kl`
  产出不同字节。wombat 固定从 ws 父目录以相同相对路径调编译器，不受影响；
  但建议 P1 顺带把行号文件名规范化为包内相对路径，使哈希与调用位置无关，
  也避免构建机绝对路径泄漏到运行时错误信息。
- 顺带观察（待讨论是否另立 issue）：不带 `--build-stdlib` 用普通
  `koala -c` 编译 `std/builtin` 触发 `_add_klass` 断言
  （`src/parser/parser.c:3489`，`kls->ts->sym_id < 0`），
  不支持的用法应报诊断而非断言崩溃。

结论：**可复现性满足整文件哈希前提，P1 可以开始**；路径规范化并入 P1。

## 8. 分期

- **P0**：可复现性验证（只比较产物，不改代码）。
- **P1**：C 端格式（24 字节头 + ITEM_EXT_PKG_DEP + FNV-1a，format_rev 暂缓）
  与编译器记录，lit 测试；切换时全量强制重建完成迁移。
- **P2**：wombat 切换到新判定，删除 6.2 清单中的旧代码。
- **P3**：编译中菱形依赖检查。
- **P4**：运行时检查与 `KOALA_DEP_CHECK`。
- **P5（另开 issue）**：只哈希接口（导出签名、常量、跨包展开的内联/泛型体），
  `src_hash`（源码内容哈希入头部）替代源码 mtime。

## 9. 测试计划

- lit：ITEM_EXT_PKG_DEP 内容正确；self_hash 可复现；菱形依赖编译报错；
  运行时不匹配 error/warn/off 三种行为。
- wombat：提前截断；外部依赖内容变更重建；touch mtime 不重建；
  `.wombat/*.deps` 遗留清理。（旧格式自动识别随 format_rev 暂缓。）
