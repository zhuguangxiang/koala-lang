# 171. 调试器与 .klc 名表评审修复（9 项）：长行/长命令/slot 宽度/段标签等

→ [返回索引](../issues.summary.md)

- [x] `l` 长源行（>511 字符）分块读入导致行号漂移：drain 续块，后续行号不漂移
- [x] 超长命令（>255 字符）截断后残余被当作下一条命令：整行丢弃并报错
- [x] `KlcLocalName.slot` 宽度：曾扩为 uint32，后按用户决定还原 uint16（用户确认够用）
- [x] `code_index` 索引约定核实正确（`mo->funcs` 稠密 0 基），两处循环补注释；名表循环跳过外部模块 @mock stub
- [x] 名表兼容机制：曾加段标签 `KLC_LOCAL_NAME_TAG`，后按用户决定删除，保留 inline 先例的 EOF 降级约定，读端补显式注释
- [x] `fini_lineinfo` → `fini_ptr_items`（通用指针条目释放，4 个调用点）
- [x] `local_names` 初始化/释放核实：`kl_new_code` / `code_free_hook` 配对，`CodeObject` 仅经 `kl_new_code` 创建，无遗漏
- [x] debug.c 多行注释风格统一（`/*` 独占一行，与 klc.c 一致）
- [x] 新增 3 个 lit 回归：test_debug_long_line / test_debug_long_cmd / test_debug_no_debuginfo

---

### 详细描述

<details>
<summary>🔍 评审发现（2026-12-19，staged 全量评审）</summary>

对 `--debug` 调试器 + simple RA + `.klc` 局部名表 staged 改动的 9 项评审发现：

1. `dbg_list_source` 的 `fgets(buf, 512)` 把超长行拆成多次读入，行计数器 `n` 虚增，`->` 标记与后续行号漂移；
2. 命令循环 `line[256]` 截断超长输入，残余部分被当作下一条命令执行；
3. `KlcLocalName.slot` 为 uint16，simple RA 不复用槽位，大函数寄存器号可能超过 65535 静默截断；
4. `load_module.c` 两处 `vector_get(&mo->funcs, code_index)` 的 off-by-one 疑点——核实为**正确**（`code_index = klc_add_code 返回值 - 1`，0 基；`mo->funcs` 跳过占位项稠密压入），但名表循环缺 @mock stub 防护；
5. `read_local_names` 依赖「count 初始化 0 + EOF fread 失败不写缓冲」的隐式兼容约定，脆弱且不可扩展；
6. `fini_lineinfo` 实际释放 4 种指针条目向量，名不符实；
7. `CodeObject.local_names` 的 init/fini 配对需审计——核实无遗漏；
8. debug.c 多行注释 `/*` 后直接跟正文，与 klc.c 风格不一致；
9. 缺少长行/长命令/旧 .klc 三个边界回归测试。

</details>

---

### 修复方案

<details>
<summary>🛠 已实施</summary>

- `src/runtime/debug.c`：`dbg_list_source` 对无换行的满缓冲块用 `fgetc` drain 到行尾；命令循环检测无 `\n` 且非 EOF 时 drain 残余，确有丢弃才报 `command too long (max 255 chars), ignored` 并忽略整条命令（恰好 255 字符且 EOF 结尾视为完整命令）；全部多行注释改为 `/*` 独占一行。
- `include/common/klc.h`：`slot` 保持 uint16（曾扩 uint32，2026-12-19 按用户决定还原）；段标签 `KLC_LOCAL_NAME_TAG` 曾新增，同日按用户决定删除。
- `src/common/klc.c`：`write_local_names` / `read_local_names` 保留 uint32 count 前缀 + EOF 降级约定（段标签已按用户决定删除），读端注释显式写明「size 零初始化 + fread 失败不写缓冲」约定及维护禁忌；slot 读写保持 uint16（曾改 uint32，按用户决定还原）；`fini_lineinfo` 更名 `fini_ptr_items`。
- `src/parser/write_klc.c`：两处 cast 保持 `(uint16_t)vreg`（曾改 uint32，按用户决定还原）。
- `src/runtime/load_module.c`：nargs 循环与名表循环补「稠密 0 基」约定注释；名表循环加 `IS_MODULE(co->owner) && co->owner != m` 跳过外部 @mock stub（方法 owner 是类，不受影响）。
- `docs/koala_debug.md` §4.2：EOF 兼容约定说明同步（slot 保持 uint16）。
- 新增测试：`test_debug_long_line.kl`（620 字符注释行后行号不漂移）、`test_debug_long_cmd.kl`（302 字符命令整行丢弃、后续命令正常）、`test_debug_no_debuginfo.kl`（`head -c -4` 去掉空名表 count 模拟无名表的旧文件，`--debug` 仍可加载运行；原名 test_debug_old_klc，按用户要求改名）。

</details>

<details>
<summary>✅ 验证</summary>

- debug：lit **717/717**（714 + 3 新增）+ C **16/16**；
- release：lit **717/717** + C **16/16**；
- asan：lit **717/717** + C **15/15**，无 AddressSanitizer 报错。

测试编写过程中另发现 `let x = <全局>` 语句无 lineinfo 的独立问题，
已另立 [issue-172](../issue-172.md) 待讨论（test_debug_long_line 已改用
函数调用作首语句，与该问题解耦）。

</details>
