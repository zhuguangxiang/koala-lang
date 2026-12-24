# 已结案问题（归档）

← 返回 [问题列表](issues.summary.md)

本页存放**已结案**的问题索引段，包括已修复问题和确认非问题的条目。详情页不再有未处理项，所有 checkbox 均为 `- [x]`。

**迁移规范**

- **迁移条件**：详情页所有 checkbox 均为 `- [x]`，所有子场景和结论均已处理。只要还剩一项未处理，就留在 `issues.summary.md`，不允许用总勾掩盖遗留项。
- **迁移动作**：把 `issues/issues.summary.md` 里的整段（`## <编号>. <标题>` + 状态行）**整块**搬来本页，状态改为 `- [x]`；将详情页从 `issues/issue-<编号>.md` 移到 `issues/done/issue-<编号>.md`，链接写作 `[详情](done/issue-<编号>.md)`。
- **编号**：沿用原编号，不复用、不重排；本页条目按编号升序排列。
- **详情页链接**：归档详情页返回索引使用 `../issues.summary.md`；指向 issues 根目录的其他详情页时使用 `../issue-<编号>.md`。
- **回归处理**：已结案条目若后来发现回归或新增子项，把详情页移回 `issues/`，索引段移回 `issues.summary.md`，并写清剩余项。

---

## 2. 没有内置 `assert`

- [x] 非问题：导入 `std/ut` 后用 `ut.assert(condition)`；裸 `assert` 不是内置符号 → [详情](done/issue-2.md)

## 5. `-e` 模式下模块名显示为临时文件名

- [x] 确认已修（2026-12-20）：`--display-name` 机制显示 `<string>`/`<stdin>`（与 `-e` 同批引入），各显示面无临时文件名泄漏；parse_args.test Case 21/22/24 锁定 → [详情](done/issue-5.md)

## 9. 误写 `p.0` 访问元组元素时，koalac 段错误

- [x] 已修复：`p.0` 现在产生编译诊断，不再导致 `koalac` 段错误 → [详情](done/issue-9.md)

## 18. dict 字面量混用 bool 键与 int 键时断言崩溃

- [x] 已修复：bool/int 键相等性补操作数类型守卫，双向不再崩溃（runtime 既有缺陷，与 lowering 无关）；三构建回归 lit 724/724 → [详情](done/issue-18.md)


## 28. enum 未实现 Equatable/Hashable/Printable，泛型约束检查失败

- [x] 已修复：enum 自动实现 `Printable`/`Hashable`/`Equatable[E]`（无 `Comparable`），泛型约束、trait 变量、`hash()`/`fmt()`、跨包全部通过；顺带去掉 class 手写这两个 trait 的重复追加 → [详情](done/issue-28.md)

## 66. 无法创建空的元组列表 `list[(int, int)]`

- [x] 已修复并关闭（2026-12-20）：两条空元组列表路径均可用（构造器 + 声明类型空字面量），诊断带 file:line；新增回归 test_empty_tuple_list.kl，koala/re 绕过已清理；lit 720/720、C 16/16、全库测试通过 → [详情](done/issue-66.md)

## 79. `bfloat16` 无法构造

- [x] 已修复并关闭（2026-12-20）：构造下降已随 irgen 重写落地，cast / 字面量推断 / 比较 / max-min 均有回归覆盖；test_bfloat16 11/11（JIT 开/关），lit 720/720 → [详情](done/issue-79.md)

## 80. union 成员里可以含类型参数

- [x] 已修复（方案改为支持）：类方法 / trait 方法替换成员里的 `T`，泛型函数从实参所属成员推导 `T`；`T | int` 仍拒绝 → [详情](done/issue-80.md)

## 125. `let-else` 与 `panic()` 作终结语句：遗留项（已结案）

- [x] 已结案：`let-else` 已实现；panic 落空边决定不做、`unreachable()` 已纳入终结判定 → [详情](done/issue-125.md)

## 130. `in` 配合 `!` 与 `||`：编译断言崩溃或条件恒假

- [x] 已修复：`parse_in` 对 optional 容器报类型错误（不再断言崩溃），正确写法 `"a" in s!`；语义与报错两个用例已落地 → [详情](done/issue-130.md)

## 140. 百万级 G 的栈 guard：fence+hole 补丁会静默失效，建议 MADV_GUARD_INSTALL

- [x] 已实施：guard 改用 MADV_GUARD_INSTALL（旧内核回退 mprotect），实测 100 万 G 仅 66 VMA、正常退出，全量回归通过；不采纳 fence+hole（hole 可被填致 guard 静默失效） → [详情](done/issue-140.md)

## 141. 降低每 G 的 C 栈开销：main G 独享 8M，task 默认 512K（KOALA_MAIN_CSTACK）

- [x] 已实施：新增 KOALA_MAIN_CSTACK（main G 8M、不进池），KOALA_CO_CSTACK 只管 task 且默认 8M→512K；100 万 G 页表 8.04→5.01GB（-3GB，THREADS=2 复测确认；RSS 口径更正见 #142），lit 691/691 + C 13/13 通过 → [详情](done/issue-141.md)

## 142. 降低 parked G 的 RSS：C 栈顶与 VM 栈底共享一个物理页

- [x] 已实施：mid 下移 page/4 使空闲 G 只触 1 页，100 万真 parked G RSS 8.57→4.57GB（−47%）；并识破旧口径（THREADS=1 时 G 从未运行，4.52GB 是未运行足迹）；lit 691/691 + C 13/13（debug+release）通过 → [详情](done/issue-142.md)

## 147. `10079993` 降栈引入的 ASan 回退：512K 任务栈装不下 ASan 放大的栈帧

- [x] 已修复：`c_fiber` 拆出 `c_fiber_deep`（2M 栈）；`test_task_cstack_default.kl` 前两条 RUN 显式 `KOALA_CO_CSTACK=1M`（方案 A）；ASan lit 693/693 + ctest 13/13，debug/release 693/693 + 14/14 → [详情](done/issue-147.md)

## 148. `koalac --write-klc` 不带 `--cgen` 静默产出空 klc：运行 rc=0 无输出

- [x] 已修复（2026-12-20，方案 A）：`--write-klc` 隐含完整代码生成管线，帮助文本注明 implies --cgen；新增 test_write_klc_implies_cgen.kl；debug/release/ASan lit 各 727/727 + C 16/16/15 → [详情](done/issue-148.md)

## 151. 协程栈余量未按 region 约束：小 MAIN_CSTACK 首帧即 overflow

- [x] c_margin 按 region 计算（min(env, 可用 C 栈/2)，扣共享页）；原子化 guard/config 标志 + mprotect 警告；核实 main munmap 时机安全；测试加固 + 新增小栈用例；debug/release 693/693 + 13/13，ASan 仅剩 issue-147 既有失败 → [详情](done/issue-151.md)

## 153. fast-exit 在 map_fill/map_del 上反而更慢：与「跳过释放必更快」预期矛盾

- [x] 已结案（测量偏置，非代码回退）：随机轮序 12 轮 A/B + minor fault + callgrind 证实 fast 路径不慢于 full（alloc_obj 1.20× / map_ops 1.07× / map_fill/map_del ≈1.0×）；新增 test_fast_exit.kl 守护，三构建 lit 694/694 → [详情](done/issue-153.md)

## 154. 单行类体字段缺分号致解析器 NULL 解引用段错误（应报语法错误）

- [x] 已修复：`field_decl` 三分支补 `if ($$)` NULL 防护；缺分号报 `expected ';' or '='.`（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 696/696 + ctest 14/14 → [详情](done/issue-154.md)

## 155. 单行块内 var/let 声明缺分号致解析器 NULL 解引用段错误（应报语法错误）

- [x] 已修复：`local` 规则 `var_decl semi`/`let_decl semi` 两分支补 `if ($$)` NULL 防护（同 154）；缺分号报语法诊断（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 698/698 + ctest 14/14 → [详情](done/issue-155.md)
## 157. `pkg1_native` 用 `%s` 打印 str：参数是子串时会多输出父字符串的内容

- [x] 已修复（2026-12-20）：`swim` 改 `%.*s` + `STR_LEN`，重编 libpkg1_native.so；test_pkg_4.kl 增子串用例；debug/release/ASan lit 各 727/727 + C 16/16/15 → [详情](done/issue-157.md)

## 149. GC 无 per-P 本地分配：每次 calloc + 逐块 free，GCLocal 仅登记

- [x] 第 3–5 步全部完成（2026-12-11）：span+bump（Step 4）+ empty span madvise 回收（`KOALA_GC_MALLOC` 开关曾实现后移除，一律 span 模式）；alloc_obj 纯计算 1.55×、垃圾密集并发 4–10×（≥4P 反超 Go）；debug/ASan lit 693/693、ctest 15/14 全绿 → [详情](done/issue-149.md)


## 158. 新建调用帧残留旧引用被 GC 当作根：`gc_mark` 断言 `hdr->color != 0`

- [x] 已修复：普通调用、尾调用、JIT 直接调用/自调用、`_incr_stack_top` 建帧时清理新进入扫描范围的槽；五个 `test_gc_stale_*` 用例（默认 JIT 与 JIT=0）；Debug/Release lit 698/698、CTest 16/16，ASAN lit 698/698、CTest 15/15；性能未测 → [详情](done/issue-158.md)

## 159. OSR 入口参数守卫对自由函数不生效：`cs.nargs` 未赋值恒为 0

- [x] 已修复：加载时从 ITEM_FUNC 元数据为自由函数（含被提升的 lambda）补赋 `cs.nargs`，OSR 守卫生效；@mock stub 占槽时跳过；顺带删除 `CodeSpec` 死字段 `filename`/`line_table`；lit 709/709 + C 16/16 → [详情](done/issue-159.md)

## 166. `typeof(expr) == <type>` 编译 panic：类字面量 KLASS 操作数未物化

- [x] 已修复：EQ/NE 放宽符号常量 + isel 元类型物化 + const_copy_prop 指针相等折叠 + DCE 类符号纯度删死比较 + printer load_type；3 个回归测试全剖面 PASS，未引入新回归失败 → [详情](done/issue-166.md)

## 167. `return <局部>` 行无 lineinfo：调试器无法在 return 行下断点/单步

- [x] 已修复：`klr_build_ret`/`ret_void` 返回指令，`build_return`/`emit_ir_return`/lambda/表达式体附语句 loc；return 行可断点/单步，全剖面 lineinfo 更精确；test_debug_step STEP/RET/FINISH 定稿，lit 709/709 + C 16/16 → [详情](done/issue-167.md)

## 168. debug 剖面标量 `let` 全被 copy-prop 转发消除：`p <局部>` 只能报「已优化消除」

- [x] 方案 A 已实施：debug 剖面 const-copy-prop 不转发 let 使用 + isel 不把单使用命名局部钉进调用槽；`p y/w/a/o` 显示实值、未赋值 nil、真正无使用仍报「已优化消除」；正常剖面字节码不变，lit 709/709 + C 16/16 → [详情](done/issue-168.md)

## 169. `p` 求值期间其他线程的 G 未被冻结（in_eval 在取锁前全局快返回）

- [x] 已修复：快返回限定求值线程（`in_eval` + `eval_tid`），其他线程取锁阻塞保持冻结；test_debug_co.kl 双线程数回归（求值内 spawn 的 G 冻结到 c），lit 714/714 + C 16/16 → [详情](done/issue-169.md)

## 171. 调试器与 .klc 名表评审修复（9 项）：长行/长命令/slot 宽度/段标签等

- [x] 已修复：`l` 长行行号漂移 / 超长命令整行丢弃 / 名表 EOF 兼容约定显式注释（段标签与 slot uint32 均按用户决定还原）/ `fini_ptr_items` 更名 / code_index 约定注释 + @mock stub 跳过 / 注释风格统一；local_names 初始化释放核实无遗漏；新增 3 个回归，debug/release/asan 三套全过（lit 717/717） → [详情](done/issue-171.md)

## 173. 跨模块断点不可用：`b <func>` / `b <file>:<line>` 只搜当前帧所在模块

- [x] 已修复：`b <func>` / `b <file>:<line>` 先搜当前模块，未命中遍历其余已加载模块（kl_foreach_module，首命中生效）；方法名需 mangled 名（如 Res$use，已写入文档）；新增回归 test_debug_cross_module.kl，debug/release/asan 三套全过（lit 718/718） → [详情](done/issue-173.md)

## 174. 字段赋值语句无行号信息：`__init__` 体内 `b <line>` 失败、`s` 步入显示调用方行号

- [x] 已修复（2026-12-20）：赋值存储指令（set_field/move/set_global/seq_set 等）-g 下补语句 loc，inplace/元组/字段默认值同族一并覆盖；停下点/bt/断点登记不再借用相邻函数行；三套各 722/722 → [详情](done/issue-174.md)

## 175. `b` 支持模块名限定断点：`b <module>:<func>` / `b <module>:<line>` 精确搜索

- [x] 已实现：模块限定断点精确搜索（完整路径精确优先、唯一 `/` 边界后缀次之，歧义列候选拒绝）；`b <module>:<line>` 按行号在该模块内解析；test_debug_cross_module.kl 扩展限定形式与报错断言，文档同步，debug/release/asan 三套全过（lit 718/718） → [详情](done/issue-175.md)

## 176. 方法断点自然写法：`b Res.use` / `b use`（点号翻译 + 裸名 `$` 后缀匹配）

- [x] 已实现：点号 Class.method 翻译 mangled 名精确匹配；裸方法名按最后一个 `$` 后缀回退（精确函数名优先），全局与模块限定一致；test_debug_cross_module.kl 扩展四种方法写法断言，文档同步，debug/release/asan 三套全过（lit 718/718） → [详情](done/issue-176.md)

## 179. str view 传给 native fs 函数泄漏尾部：Path.parent() 令 mkdir/is_dir/copy 错乱

- [x] 已修复并关闭（2026-12-20，方案 D：kl_str_cstr 视图按需物化 + str 缓存 cstr、str_free 释放；kl_arg_str 调用点零改动）；debug/release/ASan 719/719、test_install 6/6、install 幂等通过 → [详情](done/issue-179.md)

## gh-135. 调试器停下点/bt 显示改 Delve 风格：func() file:line + $ 名字还原

- [x] 已修复并关闭（2026-12-20，方案 A：停下点/bt 改 `> func() file:line`，mangled `$` 显示还原为 `.`，断点回执/b 列表/寄存器报错同步；文档与 12 个 lit 同步）；debug/release/asan 均 722/722 + C 全过 → [详情](done/issue-gh-135.md)

## gh-136. wombat 以 libkoala.so mtime 作 ABI 信号：干净重链/重装即全量重建 native，内容未变也重建

- [x] 已修复并关闭（2026-12-20，SHA-256 指纹：`<dist>/.wombat/libkoala.so.sha256` 每 dist 一份、文件名即内容所属库，外部 sha256sum/shasum，无工具回退 mtime；仅在覆盖整个 dist 的成功构建后写入；install 跳过隐藏条目；新增 8 用例指纹测试）；libs 252 全过 + debug/release/asan 722/722 + C 全过 → [详情](done/issue-gh-136.md)

## gh-137. build-debug 后 native 每次全量重建：版本横幅 __DATE__/__TIME__ 破坏 libkoala.so 可复现

- [x] 已修复并关闭（2026-12-20，args.c 横幅去掉 __DATE__/__TIME__、保留 build 号；两次干净重编字节一致 7e52929e…，二次 install 14/14 ⏭，三套回归全绿） → [详情](done/issue-gh-137.md)

## gh-138. kldb `p` 仅名字查找：`self.x`/`p.x` 字段表达式与裸字段名不可打印，报错误导 optimized away

- [x] 已修复并关闭（2026-12-20，A 字段链 + B 裸名 self 回退 + C 报错细化：`dbg_cmd_p` 拆 `dbg_find_name`/`dbg_field_value`/`dbg_walk_fields`，经 `TypeObject.members`→`FieldObject.index`→`fields[index]` 取值，opt 后仍可用；优先级 局部>全局>self 字段；新增 `test_debug_field.kl` 三组；文档 §4.5/§5.6）；debug/release/asan lit 各 723/723 + C 16/16/15 全过 → [详情](done/issue-gh-138.md)

## gh-142. readline 行模式退出时无条件写全屏恢复序列导致光标 home

- [x] 已修复并关闭（2026-12-20，readline_shim.c 增 g_screen_restore 标志、仅 tty_restore_on_exit() 置位，行模式退出仅写 `\x1b[?2004l`、全屏恢复按需；新增 test_readline_exit_seq.kl script 真 pty + cat -v 抓包锁定尾部字节，旧库敏感性验证复现 bug）；全量 lit 733 过+1 unsupported、debug 用例 T1/T4 各 21/21、libs koala JIT 开/关各 118/118 → [详情](done/issue-gh-142.md)

## gh-143. kldb：等 dbg.lock 未进 GC 安全点，多线程提示符触发 GC 死锁

- [x] 已修复并关闭（2026-12-20，`dbg_lock_acquire`：trylock 自旋 100 次→`kl_enter_safepoint` 阻塞取锁→`kl_leave_safepoint`，等锁线程计入安全点，三角死锁解除；新增 `test_debug_v2_gc.kl` T4/T1 双 RUN）；全量 lit 729 过+1 unsupported、C 16/16、debug 用例 T1/T4 各 18/18 → [详情](done/issue-gh-143.md)

## gh-144. 默认 fmt 对无自定义 fmt 的类实例展开字段：module.Name{field: value}

- [x] 已修复并关闭（2026-12-20，`_default_fmt` 按声明顺序展开 `tp->fields`，str 字段加引号、字段值走 `kl_call_fmt` 尊重自定义 fmt，`__thread` 访问栈防循环/限深 16 收敛为 `Name{...}`，无 Koala 字段的类与 native 类型保持 `<module.Name object at %p>`；更新 7 个测试 CHECK + 新增 `test_default_fmt_fields.kl`）；debug/asan lit 各 734 过+1 unsupported、C 16/16 与 15/15、全量库 250 套件 0 failed、kldb demo `box = kldb-demo.Box{v: 7}` → [详情](done/issue-gh-144.md)

## gh-145. std/os native 类默认打印无信息：RawReader/RawWriter/Process 增加 native fmt

- [x] 已修复并关闭（2026-12-20，gh-144 后续：os.c 给三个纯 native 类挂自定义 fmt——RawReader/RawWriter 输出 `{fd: N, closed: bool}`，Process 输出 `{pid, exited[, exit_status], stdin/stdout/stderr}` 且只读缓存状态不 reap；raw.kl/process.kl 补 `@native fmt` 声明；更新 test_misc_4 CHECK + 新增 test_os_fmt.kl）；debug/asan lit 各 735 过+1 unsupported、C 16/16 与 15/15、全量库 0 failed、`sys.stdin` 的 inner 显示 `std/os.RawReader{fd: 0, closed: false}` → [详情](done/issue-gh-145.md)

## gh-156. SCCP 删除不可达块遗漏跳转目标块 use：continue 死循环触发 heap-use-after-free

- [x] 已修复并关闭（2026-12-24，sccp.c `remove_unreachable_blocks` Phase 2 把指向不可达块的跳转目标块操作数纳入 pass 0 清理，continue 后向引用不再写已释放块；`klr_erase_block` 释放前新增 use_list 空/use_count==0 断言）；test-asan/test-debug 各 lit 738 过+1 unsupported（唯一失败为在研 escape 既有问题，与本修复无关）、C 15/15 与 16/16，两个 test_sccp.kl 均 PASS → [详情](done/issue-gh-156.md)
