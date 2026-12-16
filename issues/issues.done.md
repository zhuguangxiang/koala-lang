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

## 9. 误写 `p.0` 访问元组元素时，koalac 段错误

- [x] 已修复：`p.0` 现在产生编译诊断，不再导致 `koalac` 段错误 → [详情](done/issue-9.md)

## 28. enum 未实现 Equatable/Hashable/Printable，泛型约束检查失败

- [x] 已修复：enum 自动实现 `Printable`/`Hashable`/`Equatable[E]`（无 `Comparable`），泛型约束、trait 变量、`hash()`/`fmt()`、跨包全部通过；顺带去掉 class 手写这两个 trait 的重复追加 → [详情](done/issue-28.md)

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

## 151. 协程栈余量未按 region 约束：小 MAIN_CSTACK 首帧即 overflow

- [x] c_margin 按 region 计算（min(env, 可用 C 栈/2)，扣共享页）；原子化 guard/config 标志 + mprotect 警告；核实 main munmap 时机安全；测试加固 + 新增小栈用例；debug/release 693/693 + 13/13，ASan 仅剩 issue-147 既有失败 → [详情](done/issue-151.md)

## 153. fast-exit 在 map_fill/map_del 上反而更慢：与「跳过释放必更快」预期矛盾

- [x] 已结案（测量偏置，非代码回退）：随机轮序 12 轮 A/B + minor fault + callgrind 证实 fast 路径不慢于 full（alloc_obj 1.20× / map_ops 1.07× / map_fill/map_del ≈1.0×）；新增 test_fast_exit.kl 守护，三构建 lit 694/694 → [详情](done/issue-153.md)

## 154. 单行类体字段缺分号致解析器 NULL 解引用段错误（应报语法错误）

- [x] 已修复：`field_decl` 三分支补 `if ($$)` NULL 防护；缺分号报 `expected ';' or '='.`（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 696/696 + ctest 14/14 → [详情](done/issue-154.md)

## 155. 单行块内 var/let 声明缺分号致解析器 NULL 解引用段错误（应报语法错误）

- [x] 已修复：`local` 规则 `var_decl semi`/`let_decl semi` 两分支补 `if ($$)` NULL 防护（同 154）；缺分号报语法诊断（exit 255，不再 SIGSEGV）；新增 2 个 lit 负向用例；debug lit 698/698 + ctest 14/14 → [详情](done/issue-155.md)
## 149. GC 无 per-P 本地分配：每次 calloc + 逐块 free，GCLocal 仅登记

- [x] 第 3–5 步全部完成（2026-12-11）：span+bump（Step 4）+ empty span madvise 回收（`KOALA_GC_MALLOC` 开关曾实现后移除，一律 span 模式）；alloc_obj 纯计算 1.55×、垃圾密集并发 4–10×（≥4P 反超 Go）；debug/ASan lit 693/693、ctest 15/14 全绿 → [详情](done/issue-149.md)

## 160. C 侧 `kl_safepoint_poll()` 缺少编译器屏障，普通堆访问可能越过安全点

- [x] 已修复：poll 前后加 signal fence；JIT 回边根集合审计通过；新增 `c_poll_order` 汇编回归（含反向验证）→ [详情](done/issue-160.md)

## 162. `str!` 被推断为 `Sequence[str]`；`int(str)` 不支持，应用 `.to_int()`

- [x] 不修复（2026-12-16）：`str!` 报错、dict 下标比 nil 报错均属合理；转整数用 `.to_int()`，`test_gc_cms_class.kl` 已同步 → [详情](done/issue-162.md)
