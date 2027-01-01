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

## 3. `str` 没有 `find`

- [x] 已修复归档（2026-12-27）：`str`/`bytes` 补 `find`/`rfind`，为 `index`/`rindex` 别名（方法表复用 `_str_index`/`_str_rindex`、`_bytes_index`/`_bytes_rindex`），返回 -1、不抛异常，不改既有 `index` 行为；新增 `test_find_rfind.kl`，三套回归 debug/release/asan lit 784 过/3 unsupported/0 失败、ctest 18/18/17 → [详情](done/issue-3.md)

## 4. `fs.read_str` 默认 `max = 65_536`

- [x] 已修复归档（2026-12-29）：确认超限是**分配前 panic 非截断**；采纳方案 C，`read_all`/`read_str` 默认 cap 64 KiB → 16 MiB（覆盖仓库最大单文件 sqlite3.c ≈9.14 MiB；read_str 峰值 ≈2× 文件大小已写入文档；嵌入式显式传小 max）；正/负例回归入库（负例用稀疏文件绕开 gh-182）；三套回归 lit 743 过/4 unsupported/0 失败、ctest 18/18/17，libs 全绿；同批发现 gh-182/183/184 另立跟踪 → [详情](done/issue-4.md)

## 5. `-e` 模式下模块名显示为临时文件名

- [x] 确认已修（2026-12-20）：`--display-name` 机制显示 `<string>`/`<stdin>`（与 `-e` 同批引入），各显示面无临时文件名泄漏；parse_args.test Case 21/22/24 锁定 → [详情](done/issue-5.md)

## 7. 单行块里 `let` 解析失败

- [x] 已修复归档（2026-12-28）：`block` 补 8 条尾置声明产生式（let/var/const/tuple），单行块尾置声明全部可用，并恢复 #154/#155 丢失的 NULL 防护；诊断质量一并修复（`err_loc` 记录出错 lookahead，`top_stmt: error` 与 EOF 兜底均指向出错 token）；三套回归 lit 735 过/0 失败/4 unsupported、ctest 18/18/17 → [详情](done/issue-7.md)

## 9. 误写 `p.0` 访问元组元素时，koalac 段错误

- [x] 已修复：`p.0` 现在产生编译诊断，不再导致 `koalac` 段错误 → [详情](done/issue-9.md)

## 10. `ut.assert_eq` 传入可选类型时 koalac 断言崩溃

- [x] 已修复归档（2026-12-29，commit `beb8752d`）：`check_generic_bound` 断言改守卫，可选/`any`/`as` 结果等无类符号类型报 `does not satisfy constraint` 而非崩溃；2026-12-29 复核原场景（`str?`）并补回归用例，test-kl 184 用例全过 → [详情](done/issue-10.md)

## 11. 原生代码连续分配多个对象时，C 局部变量不是 GC root

- [x] 已修复（2026-12-31）：shadow stack `kl_gc_protect` 机制已落地，本次补齐 `os_pipe` / `os_run` 两处遗漏；回归 `test_gc_os_stress.kl`（stw/cms 压力）通过 → [详情](done/issue-11.md)

## 14. 数字字面量后紧跟 `+` / `-`（无空格）词法报错

- [x] 已修复归档（2026-12-27，经 gh-148，commit `949b5ed6`）：实际采用方案 A（词法删 `[+-]?` 前缀 + 语法层一元 +/- 折叠回字面量，Java/Rust 方案），非原倾向的 B；2026-12-28 复核全部复现形态通过（`2+3`/`a-1`/`(2+3)`/`[2+3,4]`/`arr[i-1]`/`f(n-1)`/`s[i+1:]`，`1e+5`/`1e-5`/`0x1F`/`-1` 语义保持）；等价测试已随 gh-148 入库（test_signed_literal_ops / test_int_lit / std test_int_literal）；klex/kparse 已迁出独立仓库，影响面失效；本单为 gh-148 重复报告，GitHub #14 以重复关闭 → [详情](done/issue-14.md)

## 18. dict 字面量混用 bool 键与 int 键时断言崩溃

- [x] 已修复：bool/int 键相等性补操作数类型守卫，双向不再崩溃（runtime 既有缺陷，与 lowering 无关）；三构建回归 lit 724/724 → [详情](done/issue-18.md)

## 19. dict 常量键应在编译期合并

- [x] 已修复（2027-01-01）：在 `emit_ir_map` 按原算法规格重写编译期去重（仅常量键、首位占位末值生效、保守判等），dict 仍 `new` + `__init__` 运行期新建、绝不进常量池；对象键/跨类型键不合并、副作用与 hash() 异常保持。新增 test_dict_const_key_merge、更新 test_dict_dup_key / test_intern_const_fold；三套回归 debug/release/asan lit 760 过 / 3 unsupported / 0 失败、ctest 18/18/17 → [详情](done/issue-19.md)

## 20. `list[uint8]` 的整数字面量收窄规则前后不一致

- [x] 已修复（2026-12-30）：`check_valist_arg()` 补调 `parse_literal_as_expected()`（无需泛型守卫，与另三个调用点一致），构造器 / 字面量 / `append` 三路径统一按期望类型收窄、越界报 `overflows`；新增 2 个回归用例（test_valist_literal_narrow / test_valist_literal_overflow），lit 752 项（748 过 / 4 不支持 / 0 失败）+ C 18/18 + 全库测试 0 失败 → [详情](done/issue-20.md)

## 23. 全局可选变量判空收窄后使用，ir_cast panic（既有缺陷）

- [x] 已修复归档（2026-11-22，commit `44b1c754`）：shadow LOAD 对 `VAR_SCOPE_GLOBAL` 先 `klr_build_get_global` 再按需 cast（顺带补齐字段 `klr_build_get_field` 路径），与 #25 同根因一次结掉；回归 `test_narrow_global.kl` 同提交落地；2026-12-28 复核原复现与整跑在 koala / koala -O / --no-jit 及 debug HEAD 均通过，收窄域内回写不崩 → [详情](done/issue-23.md)

## 25. 全局 trait 类型变量经 `is` 收窄后使用，ir_cast panic

- [x] 已修复归档（2026-11-22，commit `44b1c754`）：与 #23 合并修复，同一处 shadow LOAD 守卫；trait `is` 收窄形态并入 `test_narrow_global.kl` 覆盖（全局/字段/局部与参数对照/否定 `is` 的 else 分支）；2026-12-28 复核最小复现在 koala 与 koala -O 均输出 `a`，原「放局部或字段」绕法不再必要 → [详情](done/issue-25.md)

## 27. 参数/实参列表右括号前换行会被 ASI 插入分号而报错

- [x] 全部结案归档（2026-12-28）：ASI 尾随 `;` 容忍已修（param_list/call_expr/index_expr/tuple_expr 6 条产生式，零冲突，test_delim_newline_semi + test_grouped_paren_newline 钉住）；剩余项**尾逗号经用户裁定为设计不允许**——调用实参/形参/下标表保持拒绝 `f(1,)`/`func f(a int,)`/`a[0,]`（方案 A 曾实现 7 条产生式后整体回滚，koala.y 与 HEAD 零差异），list/map 字面量与单元素元组的既有逗号行为不变；设计说明已入手册 Functions 节；openai_demo.kl 应去尾逗号改写（koala/openai 模块缺失为独立问题）；NULL 崩溃守卫见 [gh-178](done/issue-gh-178.md) → [详情](done/issue-27.md)

## 28. enum 未实现 Equatable/Hashable/Printable，泛型约束检查失败

- [x] 已修复：enum 自动实现 `Printable`/`Hashable`/`Equatable[E]`（无 `Comparable`），泛型约束、trait 变量、`hash()`/`fmt()`、跨包全部通过；顺带去掉 class 手写这两个 trait 的重复追加 → [详情](done/issue-28.md)

## 50. 泛型一元运算符协议分发（`__neg__` / `__bitnot__`）

- [x] 已修复（2026-12-30）：一元协议指令 `OP_NUM_NEG` / `OP_NUM_NOT` 端到端落地（parse_unary 协议路径 + isel 对象回退 + VM slot 分发 + JIT），泛型 / 用户类 / trait 值一元均可用 → [详情](done/issue-50.md)


## 51. 泛型复合赋值（`+=` / `-=` / `*=` / `/=` / `%=` 及位运算）

- [x] 已修复（2026-12-31）：类型参数经 `get_func_from_tp` 解析 trait 约束上的运算符，降级为二元协议运算 + 赋值；回归 `test_compound_assign_generic.kl` → [详情](done/issue-51.md)

## 59. 运算符按操作数类型重载（`-` 同类相减）—— 编译器级，待讨论

- [x] 已决策不放开（2026-12-30，by design）：静态单签名语义，`diff()` 为正式求差 API 而非妥协，编译器与库均不改 → [详情](done/issue-59.md)

## 62. `build_intern` 操作数个数溢出 `nargs:8` 上限

- [x] 已关闭（2026-12-28）：`build_intern` 已移除，构造改为 `new`+`__init__` / 逐对 `seq.set` / `build_tuple`（nargs 12 位 + 显式上限兜底）；溢出统一被 `nlocals + max_call_args > 256` 编译期检查先行拦截，254/255/300/5000 元素边界实测通过，截断 nargs 不再静默进字节码 → [详情](done/issue-62.md)

## 66. 无法创建空的元组列表 `list[(int, int)]`

- [x] 已修复并关闭（2026-12-20）：两条空元组列表路径均可用（构造器 + 声明类型空字面量），诊断带 file:line；新增回归 test_empty_tuple_list.kl，koala/re 绕过已清理；lit 720/720、C 16/16、全库测试通过 → [详情](done/issue-66.md)

## 68. `BufReader.read_line` 保留 CRLF 中的 `\r`

- [x] 已修复归档（2026-12-29，commit `3ac4c639`）：`read_line` 剥 `\n` 结尾行的 CRLF `\r`（EOF 截尾行保留、孤立 `\r` 不算行尾，均已拍板），与 `Lines` 行为一致，redis 绕过已删；回归 `test_read_line_byte.kl` 11/11；`std_io_api.md` 条目不一致裁定不处理 → [详情](done/issue-68.md)

## 75. trait 值上的运算符：一元运算符与边角情况

- [x] 已完成（2026-12-30）：除法已对齐；一元随 #50 落地、`uint64` 无 `__neg__`（具体值 `-x` 编译报错；按 not_impl 设计保留其 `Arithmetic` 声明未改）、trait 值算术/比较/位运算回归齐备（`test_num_ops.kl` / `test_unary_protocol.kl`） → [详情](done/issue-75.md)


## 78. 窄浮点类型的常量比较在后端失败

- [x] 已修复归档（2026-11-14，commit `6cdd2181` feat:inlne&jit）：`isel_lower_binary` 的 `c1 && c2` 分支由 `UNREACHABLE()` 改为 `lower_const` 物化左操作数后退回 reg 路径（原建议策略二，现 isel.c:394）；2026-12-28 复核全部形态通过（float32/float16/bfloat16 常量比较，JIT/解释器/-O SSA/--no-inline/AOT 全路径）；test_number.kl less_f32 内联覆盖该分支，直接比较形态专名用例待补 → [详情](done/issue-78.md)

## 79. `bfloat16` 无法构造

- [x] 已修复并关闭（2026-12-20）：构造下降已随 irgen 重写落地，cast / 字面量推断 / 比较 / max-min 均有回归覆盖；test_bfloat16 11/11（JIT 开/关），lit 720/720 → [详情](done/issue-79.md)

## 80. union 成员里可以含类型参数

- [x] 已修复（方案改为支持）：类方法 / trait 方法替换成员里的 `T`，泛型函数从实参所属成员推导 `T`；`T | int` 仍拒绝 → [详情](done/issue-80.md)

## 94. phi coalescing 把常量当空区间，导致两个循环的累加器被合并到同一个 local

- [x] 已修复并验证（2026-12-26）：常量按 phi copy 落点计算真实区间 `[min-1, max)`（`_const_interval()`），共享常量不再错误桥接活跃范围交错的两个 phi，同时保留 `swap` 类合法桥接合并；新增 `test_phi_const_coalesce.kl` 6 场景双 RUN，`test_ssa_parallel_copy.kl` 原样通过，debug/asan 全量回归双绿（lit 752/1/0，C 18/18·17/17） → [详情](done/issue-94.md)

## 95. unary 语义未整改：uint64 `~x` 得 int64、NEG/NOT tag 不一致、JIT 镜像分歧

- [x] 已完成（2026-12-30）：`~` 按符号拆为 `OP_INT_NOT` / `OP_UINT_NOT`，结果 tag 由 opcode 静态决定（DESIGN §5.3 例外段已删）；VM 与 JIT 一致，`test_unary.kl` 含 JIT 开/关全绿 → [详情](done/issue-95.md)


## 101. 数值类型字符串解析 API（from_str 家族）

- [x] 已完成（2026-12-27）：以 str 实例方法落地——`to_int`/`to_int_or` 加 `base`（2–36，非法 base panic），新增 `try_to_int(base) int?`/`try_to_float() float64?`；`intobj.c` 死代码已删，from_str 静态家族被取代；新增 test_str_to_int_base(_panic).kl，全量回归绿 → [详情](done/issue-101.md)

## 110. 用户类实例的索引会让编译器 abort

- [x] 已修复（2026-12-31）：主体（`x[i]` / `x[i] = v`）与索引复合赋值 `x[i] += v` 均已修；list/dict/用户类（`__getitem__`/`__setitem__`）通过，对象与下标只求值一次；回归 `test_compound_assign_index.kl` → [详情](done/issue-110.md)

## 125. `let-else` 与 `panic()` 作终结语句：遗留项（已结案）

- [x] 已结案：`let-else` 已实现；panic 落空边决定不做、`unreachable()` 已纳入终结判定 → [详情](done/issue-125.md)

## 126. 解析与诊断问题：空 case 臂 EOF 无行号、case is 换行体须花括号、裸 var 静默失败、方法链断行

- [x] 全部结案归档（2026-12-28）：①空 case 臂增 `CASE case_pattern_list ':' error` 产生式，定向报 `expected a statement in case body.`（行列齐全，仍按设计拒绝空臂）；②多语句体必须花括号（设计如此）——复测更正原边界（无花括号多语句体对值/类/泛型臂一律拒绝，并非仅泛型），回退一度误改的「接受多语句换行体」逻辑、恢复原语法（零冲突零警告）；③函数体裸 var/let 静默失败已被近期 NULL 守卫加固顺带修复（现报 `expected a type or '='.`），加测试钉住；④方法链断行经用户裁定「不是问题」（设计如此）不修；新增 test_case_body_multistmt.kl（花括号多语句可用）/ test_case_body_errors.kl（无花括号拒绝+空臂+裸 var/let），构建加 bison -Wall -Werror，三套回归 741/4/0、ctest 18/18/17；已入手册 switch 节 → [详情](done/issue-126.md)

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

- [x] 已修复：`field_decl` 三分支补 `if ($$)` NULL 防护；缺分号报语法诊断（exit 255，不再 SIGSEGV）。2026-12-28 发现修复从未提交（HEAD 仍段错误），已随 #7 恢复防护并重建 test_missing_semi.kl → [详情](done/issue-154.md)

## 155. 单行块内 var/let 声明缺分号致解析器 NULL 解引用段错误（应报语法错误）

- [x] 已修复：`local` 规则 `var_decl semi`/`let_decl semi` 两分支补 `if ($$)` NULL 防护（同 154）；缺分号报语法诊断（exit 255，不再 SIGSEGV）。2026-12-28 发现修复从未提交（HEAD 仍段错误），已随 #7 恢复防护并重建 test_missing_semi.kl；`{ var x int }` 随 #7 转为合法 → [详情](done/issue-155.md)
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
## gh-146. CMS 并发 GC v4.6 实施总跟踪：SATB + 惰性栈 + 并发清扫

- [x] 已完成并关闭（2026-12-23，步骤 0–6 全部完成 + gc.c 退役，容器缺口全闭合；决策 B 拆出 gh-152 独立跟踪）：步骤 0 副本+原子六态+生命周期；步骤 1 WBCache（27 断言）；步骤 2 屏障原语+class JIT helper+list 全写点（2.1/2.2/2.3✅）；步骤 3 状态机 STW-1/CO_MARK/Remark+gc_epoch 双通道+双读 tag+交错测试（清扫暂 STW）；触发模型重构（minor 增长+major 压力阀**固定 max 80% 不可配**+防抖动+OOM 门等待回退）；缺陷 B1/B1-R 修复（A″：stable/volatile 拆分+finish seqlock 发布 gc_wb_store_one）+ B3 修复（mcache 断言移入停稳区）+ clang 原子内建可移植性修复；白盒 74/74，debug×3/release/asan 三套全绿（lit 737/0 失败，C 18/18·17/17），asan 新旧压力 12/12；步骤 4 review 完成（设计升 v4.7：R1 取走式清扫/R2 实时原子计数/R3 分配盖 epoch + G1–G8），4.0✅ 设计修订 + 4.1✅ 基础设施 + 4.2✅ 取走式并发扫（gc_co_sweep 摘下→独占扫→归类归还，Remark 发布 CO_SWEEP 恢复世界，B3 移 Remark 末，span 29/29、cms 87/87）+ 4.3✅ sweep-on-take+G2（gc_span_get 锁内 as-is 摘链 + gc_refill 锁外独占扫，内层 cur 不覆写/外层归还 central，钩子深度断言+契约入 gc.h，stats 清扫字段原子化，cms 100/100，三套全绿、debug+asan 压力 18/18×2、cms≡stw 三 profile 一致）+ 4.4✅ 大对象并发清扫（gc_co_sweep_large 批量游标摘链 GC_LARGE_BATCH=8/SCAN=64+锁外 free，判定/释放共享件 gc_large_sweep_one/free，删 Remark STW 大扫，GC_LARGE 宏卫生修复，cms 112/112；附既有断言多加载 straddle 误报修复 B4：单次快照，asan cms_stress3 ×200=0、三套全绿、压力 18/18×2、cms≡stw 三 profile 一致）+ 4.5✅ 回退/gc.collect/G4 复核+白盒（§9.1/§9.2/G4 均成立；test_fallback_full 13 断言 + test_g4_force_full_persists 4 断言，cms 129/129；fallback 入口 cur[] 全空 debug 断言；压力门槛脚本 test/stress/gc_cms_stress.sh 三 profile ×40=0/160、cms≡stw 三 profile 一致；M6 阻塞 M 简化已拍板不另立 issue）+ §9.2 异步触发优化 A（minor 触发改 gc_cms_kick 异步、显式 collect/OOM 门仍同步，cms 134/134、三套全绿、压力×40=0/160、cms≡stw 一致、周期 11vs10；B 显式 collect 挂起 G 已拍板暂缓、gh-149 独立跟踪）+ 步骤 0–4 全量 review 修订✅（2026-12-22，设计升 v4.9：R-A seqlock 写侧 fence+扫描侧 payload relaxed 读 / R-B ticket done_freed 快照 / R-C 小对象清扫一次性摘链（O(|partial|×|full|)→单趟）/ R-D trigger CNT_* relaxed+kick 窗口文档化+自旋 pause+cms 范围约束入 gc.h；白盒 test_co_sweep_mixed_lists +9 断言 cms 143/143，三套全绿 lit 737/0/1 + C 18/18·17/17，压力三 profile ×40=0/480，cms≡stw 一致 sum=95769750）；步骤 5 修订为 5.0–5.4（2026-12-22 拍板：5.0 统计基础设施含 std/gc 暴露 / 5.1a VERIFY 分级含回退路径 / 5.1b 快照位图限 class+list+白盒故障注入 / 5.2 压力脚本补强 / 5.3 release 基准关位图 / 5.4 回填 §14 第 3/5/8 项，第 2/7 项移步骤 6）+ 5.0✅ 统计基础设施（stw1/stw2 停顿+fallback 原因码+pressure/buffer 回退计数，std/gc 与 GC_DEBUG=stats 暴露，白盒 +15 断言 cms 158/158，三套全绿、压力三 profile ×40=0/480、cms≡stw 一致、std 库重建 260 组 0 失败）+ 5.1a✅ VERIFY（设计升 v4.10，定位修订：debug/asan 编译期强制 `#ifndef NDEBUG` 含回退、release 完全编译剔除、取消 KOALA_GC_VERIFY 运行时开关；gc_verify_marked 全堆局部检查「根皆黑+无灰+黑块子引用非白」等价「可达⇒黑」，gc_verify_scan 镜像 gc_mark 豁免 BYTES/NOSCAN，入口断言 mcache 已 flush；白盒 +7 含 3 fork 死亡测试 cms debug/asan 165·release 158；修两处缺陷：死亡测试补 flush、遍历补 kind 过滤；三套全绿 lit 737/0/1 + C 18/18·18/18·17/17、release nm 无 gc_verify、压力三 profile ×40=0/480、cms≡stw 三 profile 逐字一致 sum=95769750、std/koala 库重建 252 组 0 失败）+ 5.1b✅ 快照位图（设计升 v4.11；debug/asan 编译期、release 剔除，opt-in snap_enabled 至步骤 6 决策 B；HashMap 指针集作旁路位图+独立遍历栈+gc_mark 快照分支置于颜色检查前，STW-1 建位图（E1 扫全部 G 栈）/Remark 末审计「快照可达⇒已标记」/回退只丢弃不审计；白盒 +6 含 fork 故障注入死亡测试 cms debug/asan 171·release 158；三套全绿 lit 737/0/1 + C 18/18·18/18·17/17、release nm 无 gc_snap、压力三 profile ×40=0/480、cms≡stw 三 profile ×{4,1} 逐字一致 sum=95769750、std/koala 库重建 252 组 0 失败），下一步 5.3 release 基准（关位图 B2）；5.2✅ 压力脚本补强（双相位：确定性基线 0/480 可比 + 种子化随机 KOALA_GC_PERCENT/MAX/THREADS seed=146 可复现 + 输出 sentinel 校验负向对照成立；随机相位暴露存量栈扫描竞态 → gh-150 已修复 kl_g_claim_frozen CAS 后复检 gc_epoch，复现 0/1600；门槛三 profile ×40 基线 0/480+随机 0/240=0/720、三套全绿、cms≡stw 6/6 SAME）；gh-150 回归✅ 确定性白盒 test_claim_stale_epoch（「CAS+复检」提取为 kl_g_claim_try 内联助手 vm.h，co_p.c 调用语义不变，10 断言真实切入通道编排，负向对照成立；cms debug/asan 181·release 168，三套全绿 lit 737/0/1、C 18/18·18/18·17/17，设计升 v4.13，gh-150 归档关单）；5.3✅ release 基准矩阵 26 运行全过（停顿曲线/回退率/吞吐回填 §11.2.1 + results-5.3.md，并发 régime cms 停顿较 stw 低 25–50× 且随堆/G 持平，验收 D-1 成立；压力 régime 回退主导）；期间修复 cms 退出挂起 gh-151（gc_quiesce 于 kl_m_stop 前排空在途周期，C 白盒 7 断言 + lit 退出回归，debug ×150=0 挂起，三套全绿 lit 738/0/1·cms 188/175、压力 0/720、cms≡stw 6/6 SAME，设计升 v4.14）；5.4✅ 回填 §14 第 3/5/8 项（设计升 v4.15 + results-5.4.md + §11.2.2，零代码改动测量：callgrind debug VERIFY 3.70% 全程序指令≈0.28ms/周期、stw helper 21.0 Ir/写≈1.96ns/写（cms 活跃屏障仅 +0.7–2.4%）、S1 上限 50ms 维持（scan 峰值 ≤7.638ms ≥6.5× 余量）、gdb 开 snap debug STW-1 +0.3–0.5ms/峰值 2–3.4ms；第 2/7 项移步骤 6），**步骤 5（5.0–5.4）全部完成**；6.1✅ dict entries GC 块化 + 屏障（2026-12-23，设计升 v4.16，留档 results-6.1.md：`DictEntries`/`dict_entries_type` 整块容量扫描 C1/M3 + `owner`/`entries_blk` 经 `gc_wb_store_ptr` 发布 + set/del/resize/clear/fini 全写点 + 回调前复制保护；回归 lit `test_gc_cms_dict_satb.kl` 4 RUN + 压力第三负载，三套 gate lit 739/0/1 + C 18/18·18/18·17/17、压力三 profile ×40 基线 0/720 + 随机 0/360 = 0/1080、cms≡stw 一致；§14 第 2 项计数口径已测：entries 块 72 + 40·cap 字节计入堆、indices 仍 malloc，2000 dict × 24 entry +2004 块/+≈2.6MB；一次孤立 SIGABRT 定位为负载超配额真 OOM（cms/stw 皆现、零 VERIFY/断言失败），负载改「48 worker × 24 entry + 显式 gc.collect」后 P=32 并行 192 次 0 失败）；6.5✅ 其余写点审计 + R6 复核（2026-12-23，设计升 v4.17，留档 results-6.5.md：审计暴露**存量追踪缺口**——`gc_scan`/`gc_expand` 只调 `tp->_mark`、不按 `_nfields` 兜底，`instance_mark` 仅 `kl_new_type` 挂载，故 `kl_reg_type` 注册的静态 native 类型字段在 **stw/cms 两模式皆漏标**（`re.compile` 后 churn+collect 读 groupindex → dict 断言 rc=134，默认 stw 即现）；按拍板 **B** 给 7 个静态类型补显式 `_mark`（re.Pattern/zlib.Decompress/binary.BinReader/socket 四地址），**不**加 `_nfields` 兜底；发布后覆写接 `gc_wb_store`（zlib `_publish`/`_set_tail`、re `_pattern_init`，先构造新值再屏障存储）；R6「channel 缓冲/timer 堆」本仓不存在记 N/A，根/perm 写点由「STW-1 快照旧值 + §3.2 新值定理」确认无需屏障（A3 措辞更正）；新回归 `test_gc_native_fields.kl` 5 用例 × 3 RUN，三套 gate lit **741/0/1** + C 18/18·18/18·17/17、koala 库自测 **118/118**；release 首跑 `test_escape.kl` 一次 FAIL 定位为外部进程在 lit 窗口内改写未跟踪文件的竞态，重跑 741/0/1 且安装版/新版 dump 逐字相同）；6.3✅ collections（Stack/Deque/Queue）元素存储 GC 块化 + 6.4✅ linkedlist 节点 GC 对象化（2026-12-23，设计升 v4.18，留档 results-6.3.md / results-6.4.md：Stack `Vector`→`TValue *array+capacity+size`、Deque/Queue `Ring`→新增 TValue 专用 `GcRing`（`collections/gcring.h`，header-only 带 `owner` 判色，**common/ring.h、vector.h 未动**保 sqlite3 等非 GC 消费者）、LinkedList 节点 malloc/free→GC 对象 `ll_node_type` 并**去 sentinel 改 NULL 终止双向链**；发布新块走 `gc_wb_store_ptr`、槽写 `gc_wb_values_store`、移位 `gc_wb_values_move`，pop 靠整块容量扫描**免 shade**，unlink **先显式 shade 值再改链且绝不 free**（C4 细化），迭代器 `_mark` 补 `gc_mark(cur)`，wrap 态 flatten 换新块避开 malloc 临时缓冲；新回归 `test_gc_cms_collections.kl`/`test_gc_cms_linkedlist.kl` 各 4 RUN + 压力扩至 5 负载，三套 gate lit **743/0/1** + C 18/18·18/18·17/17、库自测 **118/118**、稳定性 **60 次 0 失败**、压力 `all 40` 三 profile 各基线 0/400+随机 0/200 = **0/1800**、cms≡stw 一致；§14 第 7 项计数口径已测：Stack/Queue/Deque **528 B/容器**（16 槽头+cap32×16）、LinkedList **64 B/节点**（16+48）**每元素一块**、24 元素/表 1536 B 为连续容器 **2.9 倍**，空容器零存储，normal 读数前必须 `gc.collect()`（小块只在 `gc_refill` 结算）；期间修掉**存量退出窗口缺陷**——`koala_finalize` 把 `kl_fini_static_types()` 排在 `gc_quiesce()` 之前致在途 CO_MARK 读已释放类型元数据（asan UAF，`test_gc_cms_exit_inflight.kl` 全套 lit 争用 2/2 必现、单跑 0/30），按 `origin/cms` 分支顺序把 `gc_quiesce()` 前置到函数首行，三套 gate 转绿；该负载不加载 collections 故与容器改动无关）；**E2 触发次数已补测（设计升 v4.19）**（此前只有字节/块数、触发次数是定性描述）：`KOALA_GC_DEBUG=stats` 数周期行 @512K，collections 14/15、linkedlist 16/17、dict_satb 17/18（cms 4P/1P），stw 对照 ±1 一致 ⇒ 两模式同等生效；6.1 周期密度亦回填；pre/post 严格周期差需重建改造前的树（git 写操作须你执行），已如实标注为「改造后基线」。**全类型 cms 验收先不放开（你裁定）**：当时 6.2 暂缓 ⇒ 步骤 6 未完成；`gc.h` 的 `gc_init` 前注释**已经授权同步**（纯注释改动）。**6.2✅ hashset 改用 dictmap + 全部 API 改造（2026-12-23，你明确指令「改造hashset，用dictmap改造，同时完成全部api的改造」，设计升 v4.20，留档 results-6.2.md）**：`HashSetObject.map` 链式 `HashMap`→`DictMap`，set 即「value 槽恒 `no_value` 的 map」，删 `HashSetEntry` 与每元素 malloc/free；**`dictmap.c` 未改一行**（屏障 6.1 已接好，换底即继承）、`common/hashmap.*` 未动；全部 API 改造（add/remove/contains/len/empty/clear/mark/free/迭代器 + 7 个集合代数，保留三分支控制流、body 收敛到 set 原语、快路径复用源 hash、回调前复制+protect），`hashset.c` 925→795 行、malloc/free 归零。**遍历顺序悬置项实证消解**：旧 `HashMap` 本就带 `ord_list` 保插入序，「100 元素乱序插入+删 1/3+重插 50」新旧序列**逐字一致** ⇒ **无可观测行为变化**，`hashset.kl` doc 改插入序属**文档纠正**而非契约收紧。**真实前后对比**（安装版 19:59 恰为改造前实现，6.3/6.4 当时拿不到）：2000 集合×24 normal **2039→4039**（1→2 块/集合）、used **373.1KB→3.1MB**（+≈2.74MB），每集合新增计堆 ≈1456 B，空集合零 entries，3 轮 churn 后**精确回基线**、checksum 648000 两侧一致；E2 触发次数（回归负载 @512K）**cms 12/13 ≡ stw 12/13**。新回归 `test_gc_cms_hashset.kl` 4 RUN（全 API × hashset/seq/iter 三源 + 类元素 hash 回调风暴），三套 gate lit **744/0/1** + C 18/18·18/18·17/17、**0 份 ASan 报告**，既有 1797 行 hashset 单测与 dict 侧 4 回归全过。两次自误均非产品缺陷（2000 集合 @512K 四配置同点 OOM = 6.1 已载明口径陷阱；`which koala` 指安装版致手动复跑打到旧码，gate 自身用本地构建故计数有效）。**压力脚本扩至 6 负载**（第六负载即该回归，sentinel + 确定性 `sum:` 行）：`all 40` 三 profile 各基线 0/480 + 随机 0/240 = **0/2160**、fail 文件 0；**cms≡stw 哨兵校验**四配置输出**逐字一致**（sum=13555980）。**步骤 6（6.1–6.5）全部完成、容器缺口全闭合**，`gc.h` 注释已同步。**gc.c 退役✅（2026-12-23，你拍板，设计升 v4.21）**：`src/runtime/gc.c`（1147 行）删除，`gc_cms.c` 成唯一 GC 实现；4 个 C 白盒测试（test_gc/shstk/proc/proc_asan）换 gc_cms.c 底座 + gcwb.c，test_gc/shstk 补 `kl_g_claim_frozen` 链接桩，ctest 钉 `KOALA_GC_MODE=stw`（三条 stw 语义断言不受外部 cms env 污染）；**测试逻辑零改动**（试装 43/43·9/9·36/36·36/36），三套 gate lit **744/0/1** + C 18/18·18/18·17/17、0 ASan 报告、0 告警。决策 B（放开 §11.2 全类型 cms 验收 + 翻转 `gc.snap_enabled` 默认值）已拆出 [gh-152](issue-gh-152.md) 独立跟踪（暂不解决） → [详情](done/issue-gh-146.md)

## gh-150. CMS GC 栈扫描认领 stale-epoch 竞态致 SIGSEGV（kl_g_claim_frozen CAS 后未复检 gc_epoch）

- [x] 已修复并关闭（2026-12-22，kl_g_claim_frozen CAS 后复检 gc_epoch，镜像切入通道双重检查；「CAS+复检」提取为 kl_g_claim_try 内联助手（vm.h）语义不变 + 确定性白盒回归 test_claim_stale_epoch 10 断言（真实切入通道编排竞态窗口），负向对照成立（去掉复检恰 2 断言红）；高并发复现 0/1600（修复前 2/1200）；全量门槛全绿（三套 lit 737/0/1、C 18/18·18/18·17/17、cms 白盒 debug/asan 181·release 168、压力基线 0/480+随机 0/240=0/720、cms≡stw 6/6 SAME sum=95769750）；设计升 v4.13） → [详情](done/issue-gh-150.md)
## gh-151. cms 退出挂起：在途异步周期停世界握手与 gc_fini_fast join 死锁

- [x] 已修复并关闭（2026-12-23，gc_quiesce 于 koala_finalize 调 kl_m_stop 之前排空在途收集请求：关触发门 + kl_enter_safepoint 计入已停 + 等 done==requests + leave_safepoint，空闲/已退出 worker 仍计入已停故凑齐 P 数完成 STW 握手；修正原「quiesce 语义并入 gc_fini_fast」——join 在拆除调度器之后太晚。gdb 双线程栈坐实根因；C 白盒 test_gc_quiesce_drain 7 断言确定性编排 + lit test_gc_cms_exit_inflight.kl 1/4P；复现循环 debug ×150=0 挂起（修复前约 1/40）；全量门槛全绿三套 lit 738/0/1、C 18/18·18/18·17/17、cms 白盒 debug/asan 188·release 175、压力 0/720、cms≡stw 6/6 SAME；5.3 基准矩阵 26 运行全过 0 挂起，设计升 v4.14） → [详情](done/issue-gh-151.md)

## gh-153. cms STW 握手被 dict 扩容无轮询 memcpy 拉长（map 系 pause_max 反劣 stw 2.7×）

- [x] 已修复并验证（2026-12-23）：dictmap.c/listobj.c 扩容 memcpy/init/resize 分块（4096 条）+ 块间安全点轮询，未 publish 新块经 shadow-stack 挂根（中途停安全：large 零填充尾 + 旧块仍存活 + 轮询点无锁）；cms map 系 pause_max 6.045/5.956/6.311 → **0.822/0.463/0.252ms**（≤1ms，反超 stw 3–9×），map_ops stw1 握手 6.03→0.06ms；新增 `test_gc_cms_dict_grow.kl` 四模式正确性回归 + bench 时延复测，三套 gate 全绿（lit 745/0、C 18/18·18/18·17/17）、吞吐持平、f1/f2 全 0；alloc_list 残差在 stw2 remark 另题 → [详情](done/issue-gh-153.md)

## gh-155. cms 串/bytes 大块路径错配：高 churn 小串打穿全局 gc.lock 护送（已修复，str_concat cms≥stw）

- [x] 已修复并验证（2026-12-24）：①`GC_SMALL_MAX` 2048→21760、`GC_NUM_CLASSES` 32→186（串/bytes 落 per-P span 无锁快路径，消除每串 calloc+全局 gc.lock；21760 保持每 64KB span ≥3 槽、186 类在 uint8_t 内、span 槽本就 memset 故 nil 语义不变）+②常规大块出生改挂 P 私有 `MCache.large_births` 无锁链、`gc_flush_mcaches` 每 STW 点堆遍历前归并、5 处 STW 断言补出生链空检查、`gc_co_sweep_large` yield 稀释每 8 批+③空 span 保留 floor 由固定 4MB 改 `max(4MB, max_size/16)`（消除①后小存活集引发的 MADV_DONTNEED 页错误风暴：madvise 1899→7、system 32–39ms 回落）。残余差距诊断：②后争用转移到 glibc malloc arena（跨线程 free），①消除 libc malloc 是正解。复测 str_concat 单 P cms 20.3 / stw 20.9ms（**1.03× 反超**）、4P cms 21.5 / stw 21.7ms（1.01×），GC 线程累计 23.2→**2.43ms**、futex 16405→292、yield 2166→440、madvise 7，stw 绝对值未回归；7 基准 4P cms≡stw 逐位一致、三套 gate 全绿（lit 745/0/1、C 18/18·18/18·17/17、0 ASan）、压力 debug 0/90·asan 0/720（40 次达门槛）、基准矩阵停顿/吞吐无回归；白盒 test_gc 43·test_gc_span 30·test_gc_cms 189·test_gcwb 27·shadowstack 9 全过；留档 docs §16.4.1、results-coperf-cms.md §5、`/tmp/gh155/` → [详情](done/issue-gh-155.md)

## gh-159. 常量元组折叠：const-copy-prop 与 SCCP 双路径折叠常量下标读（含嵌套）

- [x] 已修复并关闭（2026-12-24，9/9 项）：const-copy-prop `do_const_tuple_fold` + SCCP `eval_insn` OP_SEQ_GET 分支（嵌套逐层折 / 中间变量形态覆盖；`--ssa` 关闭 kl_optimize，SCCP 是该路径唯一折叠机会）；下标 guard 只认 CONST_INT 依据已核实（元组下标经类型检查限定有符号 int，parser.c:46）；三形态 golden（no-opt/opt/ssa）+ 嵌套强化用例；折叠核心收敛到 fold.c（`klr_fold_seq_get` / `klr_fold_range_field`），SCCP 与 const-copy-prop 共用消重（行为等价重构）；全量回归双绿（debug lit 751+C 18/18、asan lit 751+C 17/17，无 sanitizer 报错；重构后 debug 全量 751+C 18/18 复绿）；gh-157 折叠部分已迁出（本项与逃逸无关），GitHub 159/157 已同步；uint 变号 cast 两路径折叠差异另行讨论 → [详情](done/issue-gh-159.md)


## gh-160. SCCP 常量折叠/传播语义对齐 const_copy_prop（-O1/-O2 语义分裂）

- [x] 一二期完成（2026-12-26 验收）；三期剩余项并入 [gh-166](done/issue-gh-166.md) 超集伞形单逐项跟踪（项 1/2），本单关闭（superseded，非修复完成，历史保留） → [详情](done/issue-gh-160.md)

## gh-161. phi coalescing 线性区间不感知 CFG：跨回边活跃值漏判干涉，--ssa 结果错误

- [x] 已修复并验证（2026-12-26）：干涉判断改为 CFG（支配 + 活跃性，Boissinot），删除线性区间模型；LICM 提升的跨回边活跃值不再漏判干涉，then 边 copy 落在 if-then 块每轮执行（`cond_param` SSA≡VM：11/18/28）；并修复实现中过期 repr 触发 `_union_class(A,A)` 自合并清空成员表导致的不动点死循环（`_try_merge` 加 `cls_dst==cls_src` 守卫 + 合并后刷新 repr）；新增 `test_phi_cfg_interference.kl`（3 形状 n=0..5 双 RUN），`test_phi_const_coalesce`/`test_ssa_parallel_copy` 原样 CHECK 通过；驱动 `--ssa` 退役、`-O2`→SSA，回归用例与 `parse_args.test` 迁移 `-O2`；docs §2.7 更新；全量回归双绿（debug lit 753+C 18/18、asan lit 753+C 17/17，无 sanitizer 报错） → [详情](done/issue-gh-161.md)

## gh-162. irgen: range(10).end 直接字段访问在 get_field 处 panic（常量 range 未折叠）

- [x] 已修复并关闭（2026-12-26）：`emit_ir_dot` LOAD 分支把常量对象物化为匿名只读临时 local + move（与 `let` 写法同形，irgen 只发射 IR 不做优化），字段折叠留给 opt 的 `const_copy_prop`/`do_const_range_fold`（`-O1` 与一期后 `-O2` 均折为常量）；irgen 直调 `opt/fold.c` 的越层方案已否决撤回；新增 `test_range_direct_field.kl`（默认 / `-O2` 双 RUN，0/10/1/1/10/2）；全量回归双绿（debug lit 755+C 18/18、asan lit 755+C 17/17，无 sanitizer 报错） → [详情](done/issue-gh-162.md)
## gh-163. -O2 de-ssa 重命名把 optional 使用点改写为非 optional local，判 nil 失效

- [x] 已修复并验证（2026-12-26）：`phi_coalescing.c` PHASE B 新增 `_optional_mismatch` 守卫，`T?`/`T` 不匹配的使用点保留读原 SSA 值（合并/干涉/A1A2 move 均不动，move 数 4→4 不增）；新增 `test_ssa_optional_parity.kl`（-O1/-O2 × JIT/无 JIT 四 RUN）+ `test_ssa_optional_coalesce.kl`（de-ssa 后 cmpne 保持 `T?`）；4 复现 -O1/-O2 一致；-O1 默认全量 lit debug/asan 756 过/1 败（存量 readline dist）/1 不支持；-O2 库级 111/118（JIT≡无 JIT，修复前 72/118），五类 optional 现象全消除；余 7 败为存量无关问题（readline 6 段错误 -O1 同样、shlex test_lexer 1 -O1/-O2 同样）；3 个 -O2 isel 断言经守卫开关对照证明为存量缺口另立 gh-164；更正 UNWRAPPED 非死标记（insn_oper_ts 读取） → [详情](done/issue-gh-163.md)
## gh-164. -O2 下 isel 断言：双常量二元未折叠 / trait 恒等 cast 未消除

- [x] 两项并入 [gh-166](done/issue-gh-166.md) 超集伞形单逐项跟踪（项 4/5；math 触发源属项 1 float 折叠缺口），本单关闭（superseded，非修复完成，历史保留） → [详情](done/issue-gh-164.md)

## gh-165. readline.input 交互 PTY 下崩溃：JIT 段错误 / 解释器 to_obj 断言（tag>65）

- [x] 已定位并关闭（2026-12-26）：gdb 现场确认旧 `readline.klc` 的 `Editor$_edit` `OP_GET_FIELD` 读未初始化寄存器（regs[2] tag=0），非 PTY 亦稳定复现；干净重建工具链重新生成 dist 后源码零改动全绿（readline 229 测试 × 2 轮、三配置 lit PTY、用户独立全量）——根因为重构期间中间态增量编译的陈旧 dist 字节码，非源码缺陷，无需代码修复；wombat `same_toolchain` 仅比版本号是坏 klc 留存的机制（同类现象可 `wombat build --force`） → [详情](done/issue-gh-165.md)

## gh-170. nil 守卫内的 x! 告警口径不一致：-O1 报 forced unwrap of a nil value，-O2 不报

- [x] 已修复并归档（2026-12-27，方向 A，随 [gh-166](done/issue-gh-166.md) 项 6 一并落地）：取对齐 -O1（死块也报），`sccp.c` 的 `sccp_diagnose_dead_blocks` 影子上下文死块诊断使 -O2 也报死块 nil unwrap 告警，与 -O1 一致；`test/test-run/test_nil_guard_warn_parity.kl` 默认/-O2 双 RUN 断言 3 条 forced-unwrap 告警一致（`str?`/可选函数/`if x==nil{return}` 早退）；test-debug 777 发现/774 lit/3 unsupported/18 ctest 全绿 → [详情](done/issue-gh-170.md)
## gh-171. 单赋值 var 的函数值：-O2 去虚化并折 unwrap，-O1 保留间接调用（immutable 门槛）

- [x] 定方向 A 并归档（2026-12-27 用户裁定「不修，说明清楚即可」）：本质是 SSA 比传统 opt 强、非正确性问题——单赋值 var 读点在 SSA 唯一到达该 store，去虚化按定义正确；O1 immutable 门槛是非 SSA 管线的保守限制。「单定义」判据在 koala 可靠：闭包不捕获 local（`test_lambda_error.kl` 编译期拒绝）、无取地址/按引用，local var 无法经别名改写；多赋值按到达定义解析（p9 `g=twice;g=thrice;g(3)` 两侧均 9，O2 直调 @thrice）。O1/O2 代码均不改，`test_ssa_func_unwrap.kl` var_unwrap CHECK 继续锁定分歧（同 gh-168），不新增测试 → [详情](done/issue-gh-171.md)


## gh-166. 严格对齐 const_copy_prop，所有功能都对齐（含 gh-160/gh-164）

- [x] 已收尾归档（2026-12-27）：10 项全勾。项 1 float div0/mod0 IEEE 折叠、项 2 float % 负数对齐 O1、项 3 函数 unwrap cast 折叠、项 5 恒等 cast 消除（isel.c:1181）、项 6 死分支诊断口径对齐（方向 A，随 gh-170 落地）、项 7 -g 只给 O1（用户定案不补 SSA 守卫）、项 8 机制抽查 9 探针语义全等价（无代码改动）均完成；项 4 uint/int 混种窄化 isel.c:395 崩溃机制查清后**拆出至 [gh-173](issue-gh-173.md) 独立跟踪**（缺陷未修，两用例 UNSUPPORTED）；⑨三套全量回归各 777 发现/774 lit/3 unsupported/0 失败、ctest 18/18/17、ASan 0 报告、koala ws -O2 force 30/30；⑩ws/dist 刷回 -O 并重装（std/koala 工作区 force 重建全 -O，源码 dist 与已安装 md5 一致）；gh-167 readline 崩溃已修（遗留 `T? != T?` 亦已修，见 gh-167），gh-168/gh-169/gh-172 仍开放 → [详情](done/issue-gh-166.md)


## gh-167. de-ssa phi coalescing 在 local 声明处插入 class store 致 use-before-def（readline -O2 崩溃）

- [x] 全部完成（2026-12-27）：① `_store_local_class` 遍历 `def_list` 补 move（消除 verify abort）；② `_phi_optional_clash` 合并守卫（readline -O2 崩溃根因），readline -O2 force 重建后 no-jit/JIT 各 30/30；遗留 `T? != T?` cgen.c:951 崩溃亦已修：前端对 optional 变量互比干净报错（nil 字面量比较全部支持）+ slot 兜底 `_default___eq__/__ne__` 双 nil 判相等（泛型路径）；新增 test_phi_coalesce_* / test_optional_ne / test_optional_nil_compare / test_generic_nil_eq，全量 lit 777/780（3 unsupported，0 失败） → [详情](done/issue-gh-167.md)

## gh-175. test-*.sh 吞退出码：lit 有失败时脚本仍返回 0

- [x] 已修复归档（2026-12-27）：三个 test-*.sh 无 set -e 且以 echo "Done." 结尾，lit/构建失败码被吞恒返回 0；修法为构建步骤 set -euo pipefail 失败即停 + lit-tests/koala-c-tests rc 聚合（lit 失败后 C 单测照跑）+ exit $rc；验证 bash -n ×3、等价桩三路径 rc=1/0/1、全量 debug 回归 781 发现/778 lit/3 unsupported/0 失败、ctest 18/18、退出码 0；与 #8/#60（运行时 panic 退出码 0）相关但不同层，后者仍开放 → [详情](done/issue-gh-175.md)

## gh-177. range.index 实现与声明不符：按位置取元素而非查值位置，窗口参数被忽略

- [x] 三项全完成归档（2026-12-27）：项 1 `_range_index` 重写为 O(1) 查值（方向守卫 + uint64 防溢出 + 窗口归一化，未命中 -1 不抛）；项 2 补 `count`（复用 index 判存 0/1）/`__contains__`（全窗口 index→bool）/`__getslice__`（slice_adjust/slice_count，`new_end=new_start+count*new_step` 构造子 range，正/负步长与空切片均正确，语义对齐 Python）；项 3 `test_range_2.kl` 去 `not`、CHECK 锚定真实输出并补窗口/负步长/空 range/边界用例；新增 `test_range_ops.kl`，三套回归 debug/release/asan lit 784 过/3 unsupported/0 失败、ctest 18/18/17、0 ASan 报告 → [详情](done/issue-gh-177.md)

## 8. 未捕获的运行时错误退出码为 0

- [x] 已修复归档（2026-12-27，同 #60 项 1）：两处吞码点 `kl_run_init`（顶层 `__init__`，原复现所在）与 `run_main`（`func main()`）；用户裁定退出码模型 init=254 / main=253 / --test 失败=252 / 编译错误=255（koalac 已 return -1 无需改），`sys.exit(code)` 透传；`--test` 失败数收敛为固定 252（消除 256 回绕）；27 个期望 panic 存量用例 RUN 加 not + 新增 test_exit_code_{init,main,test,compile}.kl；实测 11 档退出码全中（含 JIT 变体与 spawn G 边界 0）；三套全量回归 debug/release/asan lit 各 782 过/3 unsupported/0 失败、ctest 18/18/17，脚本退出码均 0；spawn G 自身错误不影响退出码、顶层 panic 后控制流维持现状为记录边界 → [详情](done/issue-8.md)

## 60. 退出码模型

- [x] 两项全完成归档（2026-12-27）：项 1 随 #8 落地（init=254 / main=253 / --test 失败=252 / 编译错误=255，`sys.exit(code)` 透传，三套回归全绿）；项 2 用户裁定「main 没有返回值」——不支持 `func main() int`，主动退出码只有 `sys.exit` 一条通道（规范层面裁定，编译器未强制 main 签名约束，如需编译期拒绝另行立项） → [详情](done/issue-60.md)

## gh-140. `let x = }` 缺右值致解析器段错误（issue-154/155 同族新变体，单行/多行均触发）

- [x] 确认已修归档（2026-12-28 复测）：issue-7 单行块改造 + issue-154/155 同族 NULL 防护已覆盖，本轮未改代码；4 形态（let/var × 单行/多行）全部干净报 `expected an expr.` + `expected '}'.`（255）；新增 test_syntax_null_guard.kl（RHS 前缀计数锁定），三套回归 lit 各 738 过/4 unsupported/0 失败、ctest 18/18/17 → [详情](done/issue-gh-140.md)

## gh-148. 词法器把 +/- 吞进数字字面量：无空格 1+1 解析失败

- [x] 已修复归档（2026-12-27）：Java/Rust 方案——koala.l 五条数字规则删 `[+-]?`（保留指数内 `[eE][+-]?`），语法层 `expr_from_signed_unary` 把一元 +/- 折叠回字面量（2^63→INT64_MIN 特例、-INT64_MIN 与超界幅值诊断契约不变、非字面量不折叠）；新增 `signed_int_literal` 供 enum/annotation 使用，bison 零冲突；语义变化 `-1.to_str()` 现为类型错误须写 `(-1).to_str()`（全库无此写法，已入手册）；新增 test_signed_literal_ops / test_signed_literal_dot，扩展 test_int_lit 与 std test_int_literal；三套回归 debug/release/asan lit 各 727 过/3 unsupported/0 失败、ctest 18/18/17，std/koala 库与 examples 全过 → [详情](done/issue-gh-148.md)

## gh-178. koalac 段错误：func 形参表尾逗号触发 func_decl 动作 NULL 解引用

- [x] 已修复归档（2026-12-28）：`func_decl` 两分支（block 体/表达式体）补 `if ($$)` 防护，NULL 时释放 body/右值防泄漏；复测 `func f(a int,) {}` / `func f(a int,) = 1;` 均报 `expected a valid function declaration.`（255）；本 issue 为 issue-27 悬空引用 #180 的正式补号（两处引用已改指）；新增 test_syntax_null_guard.kl，三套回归 lit 各 738 过/4 unsupported/0 失败、ctest 18/18/17，bison 零冲突 → [详情](done/issue-gh-178.md)

## gh-179. koalac 段错误：语法错误 NULL 传播——case_body 空表达式与元组赋值目标 NULL 元素

- [x] 已修复归档（2026-12-28）：`case_body: expr` 补 `if ($1)`（NULL 保留空体块）、`is_noreturn_call` 补 lhs NULL 检查；同族加固 tuple_expr/元组赋值目标 push 补 `if ($4)`、call_expr/index_expr 不再包装 NULL 子表达式（释放实参/下标表）、NOT 对齐 `'?'` 防护；复测两崩溃输入均报诊断（255），release/asan 二进制探针全绿；新增 test_syntax_null_guard.kl，三套回归 lit 各 738 过/4 unsupported/0 失败、ctest 18/18/17 → [详情](done/issue-gh-179.md)

## gh-180. 语法错误恢复: index/map 空指针崩溃与 klass_list 恢复死循环

- [x] 已修复归档（2026-12-28）：B 类潜在组实证确认 2 处 SEGV + 1 处恢复死循环——`parse_index` 循环后补 `if (!arg) return`、`parse_map_entry` 前置 `if (!key || !val) return`、`klass_list error` 移除 `yy_clear_ok`（yyerrok + 无法跟随 extends 的 lookahead 反复弹栈归约同一错误产生式，EOF/保留 token 处无限循环刷屏，v9 探针证明与 NULL 无关）；其余 B 类站点实证已有下游守卫或无法产出 NULL 无需修改；38 探针复测全部有界诊断（255），10 个挂起变体全消除，release/asan 交叉探针全绿；新增 test_syntax_null_guard2.kl（INDEX/MAP/KLASS），三套回归 lit 各 739 过/4 unsupported/0 失败、ctest 18/18/17，bison 零冲突 → [详情](done/issue-gh-180.md)

## gh-181. de-ssa phi copy 提到 branch 前覆盖分支条件：-O 下 while j<n && !flag 循环体不执行

- [x] 已修复归档（2026-12-28，方案 A）：`-O` 编译「动态上界 `while j<n && !flag`」时 de-ssa 把 `flag=false` 的 phi copy 提进 pred、插在 branch 前，覆盖与分支条件共享的 class local → 循环体永不执行（plot histogram 全落最后 bin，`-O --force` 后 3/27 文件失败）；修复在 copy 落点侧拦截：新增 `_term_reads_copy_dst`，hoist 判定与 one_target 路径检查 terminator 读取、冲突改走 `_split_edge` 拆边，`_split_edge` 支持双目标相同 branch 多边；不动干涉判断（`_value_live_out` 漏 terminator 的附注缺口留档）；新增 test_phi_coalesce_branch_cond.kl（三 RUN）+ test_ssa_branch_cond_copy.kl（dump 检查），debug/asan lit 各 743 过/4 unsupported/0 失败、ctest 18/17，plot `-O --force` 后 JIT 开/关均 27/27 → [详情](done/issue-gh-181.md)
## gh-182. bytes 大分配触发 GC 时 bytes_mark 断言崩溃（data 尚为 NULL）

- [x] 已修复归档（2026-12-29，commit `4e765a76`）：`bytes_mark` 对齐 `str_mark` 的 NULL 防护（`if (bs->data)`），大对象分配期间触发 GC 不再断言；`_bytes_init` 顺带改 int64 取参 + 负值 raise；新增 test_bytes_large_alloc_gc.kl（16 MiB/16 MiB+1/32 MiB + churn + collect + 读回），三套全量回归 lit 各 744 过/4 unsupported/0 失败、ctest 18/18/17 → [详情](done/issue-gh-182.md)

## gh-187. SSA unroll fix_exits 未判空 JMP_COND 保留槽致 segfault（-O --unroll）

- [x] 已修复归档（2026-12-30）：`fix_exits` 盲扫出口块非 phi 指令全部操作数，撞上 jmp_cond 恒 NULL 的融合保留槽（槽 1）→ `klr_is_insn(NULL)` 段错误，`-O --unroll` 编译 tarfile `header_block` 触发（循环后紧跟 if 的出口块形态）；`is_loop_val` 入口判空修复；新增 lit 回归 test_unroll_ssa_exit_branch.kl，test-debug lit 750 总/746 过/4 不支持/0 失败、ctest 18/18，install-debug + build-std-koala-examples 全绿（24 汇总 0 failed，`-O` 阶段 tarfile.klc 正常生成） → [详情](done/issue-gh-187.md)
