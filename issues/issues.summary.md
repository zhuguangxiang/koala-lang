
# 问题列表

本页是**未结案问题索引**：每个问题一个二级段落（`##`），标题不超过 80 个字符，下面只放一行状态 + 详情链接。详细描述与修复方案拆到 `issues/issue-<编号>.md`，索引页保持紧凑。

> **已结案归档**：整条 issue 已修复或确认非问题后，将索引段移到 [`issues.done.md`](issues.done.md)，详情页移入 `issues/done/`；未完成的一律留本页。

> **新条目一律用 GitHub 编号（`gh-` 前缀，2026-12-20 起）**：先 `gh issue create` 占号得 N，本地详情页 `issue-gh-<N>.md`、索引段 `## gh-<N>. <标题>`，与 GitHub 同号，关单直接 `gh issue close <N>`，不查映射。旧本地编号 `1`–`179` 停用不再分配（`1`–`29` 为历史编号，源自已归档删档的旧问题清单，原文见 git 历史），存量条目靠 [`github-mapping.md`](github-mapping.md) 对照。

**发布到 GitHub（镜像）**

- 本地 `issues/` 是**唯一事实源**，GitHub Issues 只是镜像：不要直接在 GitHub 网页上编辑内容或关单。
- 发布工具（仅存量本地编号条目）：仓库根目录执行 `koala tools/publish-issues.kl`（加 `--dry` 仅预览）。脚本解析本页 `## <编号>. <标题>` 段（纯数字编号），逐条 `gh issue create`，每条间隔 2 秒防限流；前提是 `gh` 已登录且有 repo 权限（`gh auth status` 检查）。`## gh-<N>.` 段编号非纯数字，脚本自动跳过。
- **存量镜像标题带本地编号前缀 `[#<本地编号>]`**：GitHub 编号与本地编号错位，靠前缀对照；gh- 新条目同号，标题无需前缀。
- 正文取详情页原文，去掉「← 返回」索引行，末尾附镜像来源与「以本地为准」脚注。
- 编号映射记录在 [`github-mapping.md`](github-mapping.md)（脚本维护，勿手改，仅存量条目）；**重跑脚本自动跳过已发布条目**。gh- 新条目同号，不进映射表。
- **新建 issue（gh- 规则）**：先 `gh issue create --title "<标题>"` 占号得 N（CLI 创建，非网页编辑）→ 本地建 `issue-gh-<N>.md` + 索引段 `## gh-<N>.` → 此后内容以本地为准，正文改动用 `gh issue edit <N> --body-file` 同步。
- 结案时：本地按规范归档到 `issues.done.md`；存量条目查映射表执行 `gh issue close <GitHub编号>`，gh- 条目同号直接 `gh issue close <N>`。**对照认标题 `[#编号]` 前缀 / gh- 编号，别拿 GitHub 数字编号去猜本地条目。**

**格式约定**

**索引页（本文件）**

- `## <编号>. <标题>`（存量本地编号）或 `## gh-<N>. <标题>`（新增，N 为 GitHub 编号），标题 ≤ 80 字符，保留真 `##` 以维持锚点 / TOC / 编辑器按标题折叠。
- 标题下**只放一行**：`- [x]` 或 `- [ ]` + 状态摘要 + `→ [详情](issue-<编号>.md)`（gh- 条目为 `issue-gh-<N>.md`）。
- 全部子场景都完成才打 `[x]`；部分修复留 `[ ]`，摘要里写清比例与剩余项，不要用一个总勾掩盖未完成部分。
- 格式约定与 issue 列表之间用 `---` 分隔线断开，列表区从分隔线下方开始。

**详情页（存量 `issue-<编号>.md` / 新增 `issue-gh-<N>.md`）**

- `# <编号>. <标题>`（gh- 条目为 `# gh-<N>. <标题>`）+ 返回索引链接 + 完整状态 checkbox 清单（常显，不折叠）。
- 固定两个三级小节 `### 详细描述`、`### 修复方案`，前面加 `---` 分隔线（沿用旧待办清单的约定）。
- **逐块折叠**：`###` 标题保留做锚点；小节内每个带标签的块（现象 / 最小复现 / 根因 / 边界 / 影响 / 已实施 / 验证 / 未实施 / 已知限制 / 曾否决 / 绕过）各用一个 `<details>`，summary 用「图标 + 原标签名」。

**通用**

- ⚠️ checkbox 必须是列表项 `- [x]`。`## [x] 标题` **不会渲染成勾选框**：GFM 任务列表只认列表项，标题里的 `[x]` 会原样显示。
- ⚠️ `<summary>` 后**必须空一行**，否则块内 markdown 不解析（加粗/列表/表格退化成纯文本）；`</details>` 前同样要空一行。
- 编号沿用历史原编号，不重排（条目之间存在 `#22` / `#23` 这类交叉引用）。
- **编号分配（2026-12-20 起新规）**：新 issue 一律取 **GitHub 编号**，文件名 `issue-gh-<N>.md`、索引段 `## gh-<N>.`，本地与 GitHub 同号，杜绝编号错位误关；流程见上方「发布到 GitHub」。旧本地编号 `1`–`179` 停用（`1`–`29` 为历史编号，乱序，含已修复的 22/24/29 空档），存量条目不改名、不重排，对照查 [`github-mapping.md`](github-mapping.md)。

---

## 1. `[T]` 写列表类型，报错不友好

- [ ] 未修复：语法糖 `[T]` 未实现，表达式侧 `[str]()` 能否构造待定 → [详情](issue-1.md)

## 3. `str` 没有 `find`

- [ ] 未修复：只有 `index`，方案待补充 → [详情](issue-3.md)

## 4. `fs.read_str` 默认 `max = 65_536`

- [ ] 未修复：读大文件需显式传 `max`，截断还是报错未确认 → [详情](issue-4.md)

## 6. `panic` 写 stdout 时消息丢失

- [ ] 未修复：⚠️ 原记录只有标题无正文，现象与方案均待补充 → [详情](issue-6.md)

## 7. 单行块里 `let` 解析失败

- [ ] 未修复：报 `unexpected end of file.`（无行号），多行块正常 → [详情](issue-7.md)

## 8. 未捕获的运行时错误退出码为 0

- [ ] 未修复：lit 里无法用 `not koala ...` 断言失败 → [详情](issue-8.md)

## 10. `ut.assert_eq` 传入可选类型时 koalac 断言崩溃

- [ ] 未修复：`check_generic_bound` 断言失败，已用 `next_strict()` 绕过 → [详情](issue-10.md)

## 11. 原生代码连续分配多个对象时，C 局部变量不是 GC root

- [ ] 未修复：缺原生代码临时 root 机制，中途触发 GC 会误回收 → [详情](issue-11.md)

## 12. GC 扫描 VM 栈时可能把残留值当 root

- [ ] 未修复：候选修法倾向 B（最高水位扫描），构造用例未能复现 → [详情](issue-12.md)

## 13. JIT 模式下 GC 覆盖不足

- [ ] 未修复：churn 循环可能被 JIT 优化掉，缺真实压测 → [详情](issue-13.md)

## 14. 数字字面量后紧跟 `+` / `-`（无空格）词法报错

- [ ] 未修复：根因已更正为数字规则自带 `[+-]?`，候选修法倾向 B → [详情](issue-14.md)

## 15. 原生变参 `__init__` 的实参展平只对 list 生效

- [ ] 未修复：展平条件写死 `type_is_list`，待决定是否通用化 → [详情](issue-15.md)

## 16. list 构造改为 `new` + `__init__` 的额外开销未量化

- [ ] 未修复：GC 烟测已过，吞吐/延迟基准未做 → [详情](issue-16.md)

## 17. `libs/std/dist/*.klc` 陈旧产物导致运行时 func not implemented

- [ ] 未修复：已用重新构建绕过，ABI 指纹/连带重建未实施 → [详情](issue-17.md)

## 19. dict 常量键应在编译期合并（逻辑已写好但整条链不可达）

- [ ] 未修复：算法零调用者，接入点待定，依赖 #18 先解决 → [详情](issue-19.md)

## 20. `list[uint8]` 的整数字面量收窄规则前后不一致

- [ ] 未修复：三条路径两种结果，已用辅助函数绕过，待讨论 → [详情](issue-20.md)

## 21. koala 驱动器经 PATH 找 koalac，旧安装版会静默遮蔽新构建

- [ ] 未修复：已用 install-debug.sh 绕过，驱动器解析逻辑未改 → [详情](issue-21.md)

## 23. 全局可选变量判空收窄后使用，ir_cast panic（既有缺陷）

- [ ] 未修复：shadow LOAD 未先 get_global，与 #25 同根因 → [详情](issue-23.md)

## 25. 全局 trait 类型变量经 `is` 收窄后使用，ir_cast panic

- [ ] 未修复：#23 同族形态，建议合并修复；kparse 已按绕法设计 → [详情](issue-25.md)

## 26. 泛型返回约束 trait 时交出裸对象，调用即断言崩溃

- [ ] 部分修复（1/5）：返回路径已修（`OP_DYNAMIC_CAST`）；体内 trait 分派、append 进 trait 容器仍崩 → [详情](issue-26.md)

## 27. 参数/实参列表右括号前换行会被 ASI 插入分号而报错

- [ ] 未修复：形参侧已按写法规避；调用实参侧同样触发且与 `[]`/`{}` 不一致，阻塞 openai_demo.kl 编译 → [详情](issue-27.md)

## 50. 泛型一元运算符协议分发（`__neg__` / `__bitnot__`）

- [ ] 未修复：语义层直接拒绝泛型类型的一元运算 → [详情](issue-50.md)

## 51. 泛型复合赋值（`+=` / `-=` / `*=` / `/=` / `%=` 及位运算）

- [ ] 未修复：泛型场景不走 `__i*__` 协议下降 → [详情](issue-51.md)

## 52. 语言手册后续项：P1 完整性与 P2 可选章节未补齐

- [ ] 未修复：P1 五项、P2 两项未补齐（P0 与优化项 8–13 已解决） → [详情](issue-52.md)

## 53. list 的 append/pop 注解升级：@native → @intrinsic

- [ ] 未修复：`append` / `pop` 仍是 `@native`，依赖 `OP_LIST_POP` 去留待确认 → [详情](issue-53.md)

## 54. OP_SEQ_GET_IMM / OP_SEQ_SET_IMM 负下标语义未定义

- [ ] 未修复：四个语义问题待定案 → [详情](issue-54.md)

## 55. 泛型体内 T 的点号方法调用（itab 挂接）—— 作者决定暂时搁置

- [ ] 未修复：作者决定搁置，重开前不推进任何方案 → [详情](issue-55.md)

## 56. Truthiness 协议与 all/any 函数（未拍板，不一定支持）

- [ ] 未实现：作者未最终拍板，不做也无功能缺失 → [详情](issue-56.md)

## 57. 容器协议指令族实现（VM handler / printer / isel）

- [ ] 部分完成（7/12）：5 条「已定义、未实现」 → [详情](issue-57.md)

## 58. `parse_binary` 的具名常量通道缺失（to fix）

- [ ] 未修复：两个 gap 已被测试锁定为 error 用例 → [详情](issue-58.md)

## 59. 运算符按操作数类型重载（`-` 同类相减）—— 编译器级，待讨论

- [ ] 未实现：同名 dunder 按参数类型重载被禁，库侧降级为 `diff()` → [详情](issue-59.md)

## 60. 退出码模型（待定）

- [ ] 未修复：panic 后仍退出 0；`main` 返回值被丢弃 → [详情](issue-60.md)

## 61. datetime 固定偏移时区（待设计）

- [ ] 未实现：唯一未落地的设计缺口，两个设计点待拍板 → [详情](issue-61.md)

## 62. `build_intern` 操作数个数溢出 `nargs:8` 上限

- [ ] 未修复：前端无诊断，溢出/截断的 `nargs` 会进字节码 → [详情](issue-62.md)

## 63. `if` 表达式的后续扩展（6 项，to discuss）

- [ ] 未实现：6 项延后；第 5 项已决策不支持 → [详情](issue-63.md)

## 64. 添加 fs / os API 时发现的编译器与工具问题（7 项）

- [ ] 部分修复（1/7）：`list.sort()` 已实现；余 6 项未处理 → [详情](issue-64.md)

## 65. `std/os` 的信号处理（等待并发 API）

- [ ] 未实现：等并发 API 落地后再设计（两个 API 形态待定） → [详情](issue-65.md)

## 67. `break` / `continue` 会越过函数边界找循环（潜伏）

- [ ] 未修复（潜伏）：今日不可达，随闭包一起修 → [详情](issue-67.md)

## 68. `BufReader.read_line` 保留 CRLF 中的 `\r`

- [ ] 待决策：方案已写但未实施，`Lines` 与 `read_line` 行为不一致 → [详情](issue-68.md)

## 69. 类名 / trait 名作值使用需要一致的报错

- [ ] 部分修复：元组构造已报错，未覆盖全部语境与 trait 名 → [详情](issue-69.md)

## 70. 未初始化局部变量的读取：无 definite-assignment 检查

- [ ] 未修复：编译器完全没有该分析；手册已先行描述 → [详情](issue-70.md)

## 71. `sealed trait`：封闭的实现者集合

- [ ] 未实现：待设计，与 enum、`match` 一起定 → [详情](issue-71.md)

## 72. 类型参数值当作自动 trait 传递（to support later）

- [ ] 未实现：方法调用可用，转换为自动 trait 失败 → [详情](issue-72.md)

## 73. 可变字面量与 const pool：遗留项

- [ ] 部分完成：字面量已不共享；余 3 项 + 1 个根因待决 → [详情](issue-73.md)

## 74. 字符串字面量无 `\u` / `\U` 转义，未知转义静默保留

- [ ] 未修复：三个讨论点均未落地 → [详情](issue-74.md)

## 75. trait 值上的运算符：一元运算符与边角情况

- [ ] 部分修复（1/4）：除法已对齐；一元、`uint64.__neg__`、回归测试仍缺 → [详情](issue-75.md)

## 76. 小的编译器与运行期问题（7 项）

- [ ] 未修复：7 项待修或待定 → [详情](issue-76.md)

## 77. 带显式类型实参的重复调用缺少 `make_intf`

- [ ] 未修复：第二次调用运行期崩溃；根因未定位 → [详情](issue-77.md)

## 78. 窄浮点类型的常量比较在后端失败

- [ ] 未修复：`isel.c:317: Why goes here?`；根因由读代码推断 → [详情](issue-78.md)

## 81. `T` 不能透过 `Box[T?]` 形参推断

- [ ] 未修复：`T?` 无法与 `int?` 匹配 → [详情](issue-81.md)

## 82. `as!`：已知类型时的强制转换（待讨论）

- [ ] 未实现：提案成形，待决定 → [详情](issue-82.md)

## 83. `std` 的两个缺口（`koala/tarfile` 不得不绕过）

- [ ] 未修复：`fs` 缺 `mkfifo`/`mknod`，`time` 缺日历函数 → [详情](issue-83.md)

## 84. `koala/sqlite3` 遗留项

- [ ] 未修复：9 类缺口待做 → [详情](issue-84.md)

## 85. `koala/readline` 遗留项

- [ ] 部分完成：Ctrl-Z / Ctrl-\ 已修（2026-11-08）；8 类功能未做 → [详情](issue-85.md)

## 86. enum 后续 review 场景（待检查）

- [ ] 待检查：4 个场景待补 review / 回归验证（非已确认缺陷） → [详情](issue-86.md)

## 87. 泛型规范审查发现的不一致（12 项）

- [ ] 未修复：5 项不一致 / 缺陷 + 7 项后续方向 → [详情](issue-87.md)

## 88. class 转 trait 测试发现的问题（崩溃 + 待确认）

- [ ] 未修复：2 处崩溃 + 4 项待确认 + 5 项泛型场景 → [详情](issue-88.md)

## 89. Shift 语义的遗留项

- [ ] 部分完成：主体语义已实现（2026-11-06）；5 项遗留 → [详情](issue-89.md)

## 90. `--inline` 支持多个基本块的函数（暂缓）

- [ ] 未实现（暂缓）：`can_inline` 要求单基本块 → [详情](issue-90.md)

## 91. `--inline` 扩大泛型支持（暂缓）

- [ ] 未实现（暂缓）：指令白名单、类型替换、`tp_args` 三项限制 → [详情](issue-91.md)

## 92. `--inline` 支持闭包 call 与函数类型变量 call（部分完成）

- [ ] 部分完成：immutable local 已内联；`var` / 多次赋值 / 形参 / 全局仍为 call → [详情](issue-92.md)

## 93. JIT 代码质量（阶段 3，进行中）

- [ ] 进行中：WB 寄存器缓存与分块代码区已完成；OSR 阈值调整未做 → [详情](issue-93.md)

## 95. unary 语义未整改：uint64 `~x` 得 int64、NEG/NOT tag 不一致、JIT 镜像分歧

- [ ] 部分完成：语言侧已修（2026-11-14）；JIT 侧镜像未做 → [详情](issue-95.md)

## 96. `@specialized` 泛型函数：IR 特化的开放项（6 项）

- [ ] 未修复：6 项开放点，其中 3 项尚无测试能触及 → [详情](issue-96.md)

## 97. `koala/http` / `koala/tls` / `koala/sqlite3` 的 native handle 没有 finalizer

- [ ] 未实现：等运行期有 free 通道后再补 `_free` → [详情](issue-97.md)

## 98. `koala/http` 遗留项

- [ ] 未修复：HEAD、1xx、keep-alive、解析错误上报等 5 项 → [详情](issue-98.md)

## 99. `koala/tls` 遗留项

- [ ] 未修复：无自动化测试；5 类功能不支持 → [详情](issue-99.md)

## 100. `koala/redis` 遗留项：等待 mock 注解的测试、TLS 等

- [ ] 未修复：6 项待 mock 测试 + 5 项其它遗留；TLS 部分已修 → [详情](issue-100.md)

## 101. 数值类型字符串解析 API（from_str 家族）

- [ ] 未实现：设计定案，实现未开始 → [详情](issue-101.md)

## 102. `is` / `as` 运算符语义评估与遗留项（6 项）

- [ ] 部分完成：已定规则均已实现；第 3 项（泛型实参擦除）2026-12-20 决定暂不修复，其余遗留待拍板 → [详情](issue-102.md)

## 103. 写 `koala/re` 时遇到的语言问题（6 项 + 1 项命名隐患）

- [ ] 未修复：6 项语言问题 + `RE_*` 宏前缀隐患 → [详情](issue-103.md)

## 104. JIT v2「Yowie」路线图（阶段 2–5，延后）

- [ ] 规划：v1 保持 TValue 镜像；阶段 2–5 归入 v2 → [详情](issue-104.md)

## 105. 整数扩宽后 `typeof` 不一致：编译期折叠 vs 运行期

- [ ] 待讨论：三个方案未定；测试暂用宽松 CHECK → [详情](issue-105.md)

## 106. 声明-实现欠账清单（`@native` 无 C 实现 / 类型未注册）

- [ ] 部分完成：5 个 collections 模块已对齐；7 个模块 85 个 `@native` 零实现 → [详情](issue-106.md)

## 107. `os.run` 子进程管道：大 payload 死锁 + 无 finalizer 致 fd 泄漏与 zombie

- [ ] 部分修复：死锁已由 `communicate()` 解决；finalizer 已接线但不触发 → [详情](issue-107.md)

## 108. 解构、`for` 与窄化：延后任务（6 项）

- [ ] 未实现：计划约 2026-11-28 前后启动 → [详情](issue-108.md)

## 109. `koala/re` 与 Python `re` 的未对齐项

- [ ] 未修复：8 项缺失 + 12 项行为差异 + 3 项后续 → [详情](issue-109.md)

## 110. 用户类实例的索引会让编译器 abort

- [ ] 未修复：`irgen.c:1490: Why goes here?`；已有可行方案未实施 → [详情](issue-110.md)

## 111. `enum` 作为 final class 的语法糖（planned）

- [ ] 未实现：P0 全 10 项未做；P1 仅 `switch` 语句 phase 1 完成 → [详情](issue-111.md)

## 112. switch/case 完整路线图（phase 1 + 2a 已完成；phase 3+ 规划）

- [ ] 进行中：phase 2b（暂不支持）、phase 3（optional）、#19（表达式）待做 → [详情](issue-112.md)

## 113. 运算符的副作用与显式 `pure` 声明（to design）

- [ ] 待设计：方向已倾向（D/Nim 风格 + Julia 两级），6 个设计点未决 → [详情](issue-113.md)

## 114. 支配树与 GVN 演化路径（阶段 1 已完成）

- [ ] 部分完成：阶段 2/3（Predicated GVN、GVN-PRE）与接入 koalac 未做 → [详情](issue-114.md)

## 115. 变长参数的打包 / 解包：实现现状与缺陷（待修 / 待设计）

- [ ] 待修：缺陷 A / B / C 未修，缺陷 D 暂不解决；设计未定案 → [详情](issue-115.md)

## 116. 未初始化变量的读取：无诊断 + 垃圾值 / nil / 两处段错误（待修）

- [ ] 待修：4 个独立问题（含 2 处段错误），规则已拟定待确认 → [详情](issue-116.md)

## 117. `+` on `bytes` / `str` treated as commutative：静默错值（已修；47.3 待议、47.5 待实现）

- [ ] 部分完成：主体已修（47.2）；`lsra` 兜底（47.3）待议，用户类 unary（47.5）待实现 → [详情](issue-117.md)

## 118. `in` 重构后 `bytes` / `str` 的遗留项（待定 / 待实现）

- [ ] 进行中：API 取向待定、联合收窄缺口、3 处待修、工具与产物 4 项待定 → [详情](issue-118.md)

## 119. Tuple 字面量与期望类型：失败用例（to discuss）

- [ ] 待讨论：第 1 项已解决；第 2–11 项仍未解，4 个待拍板问题 → [详情](issue-119.md)

## 120. 2026-10-28 发现的 bug（to fix）

- [ ] 部分完成：第 6/7/8/10 项已解决；内存泄漏、泛型 tuple 不变、错误恢复噪音、`?.` 仍开 → [详情](issue-120.md)

## 121. list 接口全面核对：声明-实现-trait 三方不一致 + 主流语言对齐

- [ ] 主体已修复（2026-11-22 复测）：11 个 not_impl + 4 个崩溃项 + 2 个 for-in bug 全部通过；`sort_by`/`key=`、P2 命名与语义、trait 一致性检查仍开 → [详情](issue-121.md)

## 122. 数值构造器接收 `str` 的语义（`float64("...")` / `int64("...")`）（待定）

- [ ] 待裁定：float64 字面量路径已落地；integer 侧「放行后 abort」；11 条设计点待拍板 → [详情](issue-122.md)

## 123. 版本计划与路线图（合并自根目录 plan.md / think.md / review.md）

- [ ] 路线图存档：0.8.0 第 1 项已落地、第 2 项（`A.methods()`）仍缺 → [详情](issue-123.md)

## 124. `OP_NUM_*` 全特性实现（VM handler 族）

- [ ] 大部分完成：三族 TARGET 全齐、printer 9 条 case 已补（2026-12-20）；仅剩 `num.*` 比较跳转融合未做 → [详情](issue-124.md)

## 126. 解析与诊断问题：空 case 臂 EOF 无行号、case is 换行体须花括号、裸 var 静默失败、方法链断行

- [ ] 未修复：4 项均于 2026-11-22 以 koala 0.459（build 505）探针复现 → [详情](issue-126.md)

## 127. 类型系统限制：union 不能作返回类型、tuple 不隐式上转 any、`as any` 非法、pub 函数类型别名

- [ ] 未修复：4 项均为库开发实测撞墙；可选函数类型别名经 `pub type H = func(int) int` 报语法错误 → [详情](issue-127.md)

## 128. `koala/json` 对非预期输入 panic：解析错误不可捕获、NaN/Inf 序列化无通道

- [ ] 未实现：2 项均于 2026-11-22 以 koala 0.459（build 505）探针复现；对不可信输入不安全 → [详情](issue-128.md)

## 129. 工具链静默失效：KOALA_PATH 层级错误回落安装版、wombat 吞诊断、安装驱动器缺 rpath

- [ ] 未修复：3 项均于 2026-11-22 以 koala 0.459（build 505）复现；症状均为「静默」或「缺诊断」，易被误判为编译器 bug → [详情](issue-129.md)

## 131. `/cancel` 无法中断正在运行的 agent turn（单线程阻塞在 `agent.run`）

- [ ] 未实现：Ctrl-C（SIGINT 标志）已能在检查点停住，但 `/cancel` 只能在 run 结束后丢弃残留轮 → [详情](issue-131.md)

## 132. 非 tty 下 API key 提示吞掉 stdin 第一行，命令静默丢失

- [ ] 不适用待确认（2026-12-20 退回，不 done）：demo/chat 已移除、`resolve_key()` 不存在，无代码改动；按「没有改的不要 done」退 open，候选方案备查 → [详情](issue-132.md)

## 133. native C 测试脱离回归：wombat 只收 test/*.kl，re 的 180 个 C 用例无人调用

- [ ] 未修复：`re/native/test/build-and-test.sh` 无外部调用者，91/91 不含这 180 个 C 用例；产物落源码目录 → [详情](issue-133.md)

## 134. enum 靠 int64 回退能上转成 `Equatable[int]` / `Comparable[int]`

- [ ] 未修复：`let x Comparable[int] = C.RED` 仍通过；堵漏需先确认不破坏 `let i int = c` → [详情](issue-134.md)

## 135. `Equatable[T]` 类型的变量不能参与 `==` / `!=`

- [ ] 部分完成：已定位（`Equatable[T].__eq__(other T)` 的实参是 `T`，拒绝 `e == e` 是对的，语义=itable 动态分派）；已把报错补成 `expected 'P', but got 'Equatable[P]'`，新增 2 个用例；enum 分支待看 → [详情](issue-135.md)

## 136. 本模块泛型实例上的 `is` / `as` 生成自导入，报 circular dependency

- [ ] 部分完成（2026-12-20 reopen，不 done）：circular 自导入警告已修（`switch_target_klass_ir`）；但 is/as 泛型实例化语义未完结——运行时擦除致跨实参误判（见 issue-102③，当日决定暂不修复代码），开放目标 `Box[T]` 仅警告不拒绝 → [详情](issue-136.md)

## 137. 窄浮点字面量下溢静默变 0（bfloat16 / float16 / float32）

- [ ] 待讨论：`let a bfloat16 = 1.0e-45` 静默得 0，常量 cast 却报错；报错 / 警告 / 保持 C 行为三选一 → [详情](issue-137.md)

## 138. `with` 异常路径不调用 `__exit__`：mutex 锁泄漏致死锁

- [ ] 未修复：`panic` unwind 不调 `__exit__`，`with` 资源泄漏（正常/return/break/continue 正常）；拟纯 VM 错误路径按活跃 with 栈逆序清理 → [详情](issue-138.md)

## 139. 多线程 `print` 共享 `sys.stdout` 无锁：输出重复 / 丢失

- [ ] 未修复（已实证）：MT 下共享 `BufWriter` 缓冲区无锁，输出重复+丢失+交错（t8 期望 16000 行实得 23456、1264 行损坏）；拟 Rust 式全局 stdout G-锁包住 do_print 写+flush → [详情](issue-139.md)

## 143. 协程创建吞吐：测量归因与优化方案（报告口径 Go 5–6× 差距）

- [ ] 测量归因完成、优化缓议：纯 spawn 4.1µs/G ≈24.5万/s（Go 2.5× 而非 5–6×，Go 退出弃置 parked g 不回收），报告 §6 已改双口径；用户决定暂不优化（2.5× 可接受），候选 A–E 与 stackless 评估留档 → [详情](issue-143.md)

## 144. 全 G park 死锁无检测：进程永久挂起，无诊断输出

- [ ] 未修复（已实证 rc=124）：M:N 重构丢失旧 sched.c 的 deadlock() 检测；拟 idle_wait 全 M 空闲判定 + 逐 G print_frames 诊断后 exit(1)，参考实现已从 up.patch 摘存 → [详情](issue-144.md)

## 145. 槽位调用去虚化 / 单态内联缓存（长期性能）

- [ ] IC/primitive/A' 均回退（~1.0×）；fast-exit 已实现（`alloc_obj` 1.144×）；dictmap 已实现（dict 紧凑开放寻址，`map_fill` 1.99×、`map_ops` 1.83×，hashset 待迁移）；剩余候选：int-key 内联 hash、alloc_obj 分级池（issue-149） → [详情](issue-145.md)

## 146. `sys.stdout`/`sys.stderr` 的 BufWriter 退出时不 flush：未刷输出丢失

- [ ] 未修复（已实证）：正常退出与 `sys.exit` 均不 flush Koala 层缓冲，`write_str` 后未 `flush` 的内容丢失；完整释放路径同样丢失，与 fast-exit 无关 → [详情](issue-146.md)

## 150. 协程 / JIT / GC 配置统一为 CLI 选项 + 环境变量双设置

- [ ] 已盘点 19 项（JIT 8 / GC 3 / 协程线程 8）：env 齐全，CLI 仅 --no-jit 与 --fast-exit；待确认命名风格后补 17 项 CLI，优先级 CLI > env > 默认 → [详情](issue-150.md)

## 152. ASan lit 可能静默混载安装库：lit.site.cfg.py 烘焙的 LD_LIBRARY_PATH 失效

- [ ] 已定位并绕过（重新 configure build/asan）；待讨论加固方案：lit.cfg 运行时前置 build_root/lib 或加载库路径 sanity check → [详情](issue-152.md)

## 156. GC `gc_mark` 跳过 old 块、不扫描其引用：`age_threshold` < 255 时会误回收

- [ ] 未修复：阈值目前固定为 255，问题不会触发；待讨论方案（去掉分代 / old 块当根 / 写屏障） → [详情](issue-156.md)

## 160. JIT 自递归 / 直调每次调用 frame clear 的开销（issue-158 后续性能回归）

- [ ] 4/5 完成：P1 tag-only 内联清零（fib −15% / ack −21% / tak −13%，三套回归全过）+ P3 残余差距归因（代码体积 / I-cache：冷路径占 61%，I1 缺失 ~29 ms）已完成；剩余：冷路径 outlining（省 ~42 KB）待实施 → [详情](issue-160.md)

## 161. `_incr_stack_top` 槽调用清零开销审计（P4：受调用约定约束，微优化暂缓）

- [ ] 2/3 完成：callgrind 量化（map≈4.5% / alloc≈2.5%）+ GC 约束分析已完成（memset 不可移除）；剩余：tag-only 内联微优化用户决定暂缓 → [详情](issue-161.md)

## 162. JIT GET_FIELD/SET_FIELD 等 op 寄存器缓存感知（P5）

- [ ] 4/5 完成：field/global/ref_null/upcast/nil_check 缓存感知（field bench 1.77× / global 1.69×，热循环代码 −20%，三套回归全过）；剩余：MOVE_TRUE（op 内双活路径 meet）暂缓 → [详情](issue-162.md)

## 163. 构造路径 `new` + `call __init__` 的合并分析与分级优化方案

- [ ] 分析完成（空/小 `__init__` 默认已被内联消除，实证 5 场景）；实施暂缓（用户决定）：①`__init__` 放宽内联指令上限 ②多块内联 ③`OP_NEW_INIT` 超级指令仅作最后手段 → [详情](issue-163.md)

## 164. GC STW 停顿削减：分阶段统计 / 触发策略 / lazy sweep / 并行标记 / 分代

- [ ] 步骤 1（A）+ 2（B/C）已实施：分段计时/累计统计、KOALA_GC_PERCENT（pct=400 时 alloc_obj GC 6→2 次、wall −15%、RSS +15%）、单 P 本线程回收；三套回归全过；实测修正顺序 D→F→E；剩余步骤 3–5（D/E/F）待做 → [详情](issue-164.md)

## 165. no-inline 浮点 widening 保留窄 tag：打印格式 / typeof / nil-unwrap 与 inline 不一致

- [ ] 根因已确认（isel 消除 widening cast 保留窄 tag 为文档语义；inline 常量折叠产出宽 tag 是偏离方）；波及打印格式 / typeof / 类型比较 / nil-unwrap 警告；用户决定暂不处理 → [详情](issue-165.md)

## 170. lit 下 printf|env koala 管道偶发饿死调试器 stdin，测试挂起

- [ ] 规避已实施（test_debug_co 改 sh -c 包裹 + 有界轮询，常规/满载各 10/6 全过）；根因未定位（负载相关时序竞态，取证见详情）；其余 test_debug_* 是否统一加固待讨论 → [详情](issue-170.md)

## 172. `let x = <全局>` 语句无 lineinfo：调试器首停/断点跳过该行

- [ ] 复现确认：名表完好（`p x` 显示实值），仅该行无 lineinfo；`b <行>` 报 no line、首停跳过；与 issue-167 同类，修复待指令 → [详情](issue-172.md)

## 177. 调试器 `l` 无法解析相对源码路径：预编译外模块列源码失败

- [ ] 未修复：lineinfo 存编译时相对路径、`dbg_list_source` 直接 fopen 无解析；测试已绕过（cross_module 移除 `l`），方向待讨论（A 过渡 / C 终态） → [详情](issue-177.md)

## 178. seq 字面量 `for` 单步幻影回退：融合比较分支（`jmp_int_lt`）丢 loc

- [ ] 未修复：range/iterator 的 for 幻影本轮已修（irgen 补 loc + 孤儿 loc 过滤）；seq 字面量因 cgen 融合分支丢 loc 仍幻影，影响所有融合条件分支，待讨论 → [详情](issue-178.md)

## gh-139. kldb 无赋值能力：`p p.y=3` 误报 no field，拟增独立 `set` 命令

- [ ] 未实现：已选方案 A（独立 `set` + 字面量右值 + 类型校验，`p` 只读）；局部/全局类型校验来源待决 → [详情](issue-gh-139.md)

## gh-140. `let x = }` 缺右值致解析器段错误（issue-154/155 同族新变体，单行/多行均触发）

- [ ] 未修复：`let`/`var` 带 `=` 但右值缺失、后接 `}` 时 koalac NULL 解引用段错误（exit 139）零诊断；EOF 形态正常报错；待 gdb 定位动作补 NULL 防护 → [详情](issue-gh-140.md)

## gh-141. kldb v2：主循环迁移到 Koala（libs/koala/kldb）+ 命令行增强 + 协程支持

- [ ] 进行中（5c/8）：调研 + C 侧 + libs/koala/kldb 包 + 交互增强（4a help/前缀/alias、4b readline 行编辑/历史/Tab 命令名补全）+ 5a 断点管理（enable/disable/ignore/tbreak/info break）+ 5c 查看增强（info locals/args/frame、l <n>/l <file>:<n>、locals() 原语，v1 后备同步）完成；5b 条件断点、5d set（gh-139）、5e 局部名补全、display、6 协程均暂缓，P2 输入加固（R2/R3）/P3 A′ 决策文档列入跟踪；下一步 7 脚本/tty；732/732 + C 16/16 → [详情](issue-gh-141.md)

## gh-148. 词法器把 +/- 吞进数字字面量：无空格 1+1 解析失败

- [ ] 待修复：koala.l 五条数字规则带 `[+-]?` 前缀，二元 +/- 后紧跟数字无空格时符号被吞进字面量（`print(1+1)` 解析失败、`print(1 + 1)` 正常）；语法层已有一元 +/-，方案为删词法前缀 + INT64_MIN 特例迁移，等待确认 → [详情](issue-gh-148.md)

## gh-149. 显式 gc.collect 挂起 G、不占住 M（cms M6 优化 B，已拍板暂缓）

- [ ] 暂缓（2026-12-22 拍板）：可行性三前提 + 补充核实（M:P 静态 1:1 无 handoffp、工作窃取缓解占 M 影响）已留档；A 已解决主要矛盾，待「多 G 频繁 gc.collect 实际场景或 benchmark 佐证」再重启 → [详情](issue-gh-149.md)

## gh-152. cms 全类型验收放开与 gc.snap_enabled 默认值翻转（决策 B，待拍板）

- [ ] 待拍板（2026-12-23 拍板：独立 issue 跟踪，暂不解决）：gh-146 遗留的两个收尾决策——放开 §11.2 全类型 cms 验收 + `gc.snap_enabled` 默认 0→1；技术前提已具备（步骤 6 容器缺口全闭合、gc.c 退役），维持现状无功能损失（cms 仍 opt-in、白盒显式开快照）；**全量 cms 试跑已零失败**（2026-12-23 导出 KOALA_GC_MODE=cms：三套 gate lit 744/0/1 + C 18/18·18/18·17/17、0 ASan 报告，全量库 4408 断言 0 失败）；**co_perf 收益实测**（同日，留档 results-coperf-cms.md）：alloc_obj 单 P 1.80× 反超 Go、alloc_mt 1.5–1.9×（P=8 追平 Go），str_concat 代价场景慢 2× 已归因大块锁护送（判别实验：改 span 路径 cms 反超 1.25×，非 cms 本征）；**时延补测** cms 最大停顿普遍低一个数量级（alloc_mt P=8 21.9×、累计 125×），map 系反劣 2.7× 根因已证实另立 gh-153（已修复归档，见 issues.done.md） → [详情](issue-gh-152.md)

## gh-154. return 脱离函数作用域致 parse_return 空指针 SIGSEGV（顶层 if/for/while 体内 return）

- [ ] 已立单（2026-12-23 复现取证；**用户裁定暂不修复**）：顶层 `if true { return }`（及 for/while 体内 return）使 `parse_return`（parser.c:4114）对 `get_current_function()` 返回的 NULL 无条件解引用 `fn_sym->ret` → SIGSEGV（139，debug/release 皆现，gdb 栈坐实）；对照 `parse_break/continue` 有 `find_loop_scope` 判空守卫而 return 缺同类函数上下文守卫，irgen `build_return`（irgen.c:3001）同缺口；方案为镜像守卫干净报错「return statement must be inside a function.」+ 回归测试；关联 gh-40（关键字文案）/gh-44（break/continue 越界，潜伏）均不同 → [详情](issue-gh-154.md)

## gh-166. 严格对齐 const_copy_prop，所有功能都对齐（含 gh-160/gh-164）

- [ ] 进行中（2026-12-27）：项 1 float div0/mod0 IEEE 折叠、项 2 float % 负数对齐 O1、项 3 函数 unwrap cast 折叠已完成（项 3 折在 de-ssa 清理 pass `ssa_copy_prop.c`，新增 1 个双 RUN IR 对拍 + 2 个三 RUN 运行用例，test-debug 766 lit/18 ctest 全绿）；余 ④内联后窄化双常量（isel.c:395）⑤恒等 cast（isel.c:1181）⑥死分支诊断口径⑦-g let 名字保留待验证⑧机制抽查⑨三套全量。伞形单立项（2026-12-26）吸收 gh-160 三期与 gh-164 全部剩余项（两单已关闭并入 done/）；uint 变号 cast 已实证对齐（gh-159 注记过时）。逐项实现+双 RUN 对拍；2026-12-27 逐包台账（详情页）：koala ws 30 包 `-O2` force 编译 30/30，119 个测试文件在 `-O1`/`-O2` 两种测试驱动 × JIT/no-jit 下均 119/119 全过；`re/test_unicode.kl` 原缺 `@test` 导致 7 个用例空跑，已补属性并复验 7/7（结论仅限 koala ws，项 4/5 的 -O2 isel 崩溃仍未修） → [详情](issue-gh-166.md)

## gh-167. de-ssa phi coalescing 在 local 声明处插入 class store 致 use-before-def（readline -O2 崩溃）

- [ ] 两处修复 + readline 收口（2026-12-27）：① `_store_local_class` 改为遍历 local 的 `def_list`、在每个定义指令后补 `move lc, src`（消除 verify abort）；② 新增 `_phi_optional_clash` 合并守卫，拒绝「PHI 归并让块内读点丢掉 optional」的合并（gh-163 守卫只覆盖非 PHI 成员，PHI 走 `replace_all_uses_with` 绕开；readline -O2 崩溃即此：`cmpne _Key?, nil` 变 `cmpne _Key, nil` → isel `OP_NUM_NE` → 兜底 `__ne__` 把 `nil != nil` 判为真）；`-O2` 用 `--force` 重建 readline 后 rl_mem.kl no-jit / JIT 各 30/30 通过（`R=ab`）；新增 `test_phi_coalesce_optional_phi.kl`（默认 / `-O2` 双 RUN），全量 lit 763/764（1 unsupported）+ ctest 18/18 绿；遗留未修：`T? != T?` 在 `cgen.c:951` 断言、兜底 `__ne__` 的 nil 语义 → [详情](issue-gh-167.md)

## gh-168. float `%` 常量折叠与运行时结果不一致（-5.0 % -3.0 折叠得 -5，运行时得 -2）

- [ ] 暂不修（不在 gh-166/gh-167 对齐范围，单独登记）：对齐后 `-O1` 与 `-O2` 常量折叠结果一致，但与运行时不一致（`-5.0 % -3.0` 折叠得 -5、运行时得 -2）；折叠侧三处 `fmod + (res<0) res+=y`（const_copy_prop.c / sccp_fold.c / parser_expr.c），运行时纯 fmod（解释器 `_float_mod`、JIT `emit_float_mod`），语义待议；2026-12-27 裁定：编译期保持对齐 `-O1`、折叠侧不动，分裂由本单跟踪 → [详情](issue-gh-168.md)

## gh-169. @intrinsic 内建 len/hash 当函数值调用 panic：unreachable code executed

- [ ] 待议方向（2026-12-27 立项）：`len`/`hash` 标 `@intrinsic`、函数体空，只在直接调用点降级为专用 IR 指令（`%1 = len %0 Sized`）；取作函数值后是真实 `call @len`，落到空体编译出的 `unreachable` → panic，`-O1`/`-O2`/no-jit/`--no-inline` 表现一致，`@native` 的 `round` 当值正常；方向 A 值调用也做 intrinsic 降级 / B 补 @native 实现 / C 编译期拒绝取作值 → [详情](issue-gh-169.md)

## gh-170. nil 守卫内的 x! 告警口径不一致：-O1 报 forced unwrap of a nil value，-O2 不报

- [ ] 待议方向（2026-12-27 立项）：`let x T? = nil; if x != nil { x! }` 在 -O1 仍报 `forced unwrap ('!') of a nil value`（`const_copy_prop.c:549-559` 逐块扫描、不判可达性），-O2 SCCP 只诊断可达块故不报；`str?` 与可选函数均触发；与 gh-166 项 6 的错误侧同源，方向须一并拍板 → [详情](issue-gh-170.md)

## gh-171. 单赋值 var 的函数值：-O2 去虚化并折 unwrap，-O1 保留间接调用（immutable 门槛）

- [ ] 待议方向（2026-12-27 立项）：`var a IntFn? = twice; a!(3)` 在 -O1 保留 `cast %a` + 间接 call，-O2 折成 `call @twice [const], 3`（非可选 `var f IntFn` 同样）；根因是 -O1 `inline.c:376-388 resolve_func_value()` 要求 local **immutable** 且单定义，-O2 SSA 重命名只看单一定义；`let` 与 int 的 var 无差异，运行结果两路径一致（纯优化强度差异，非正确性）；方向 A 登记不修 / B 放宽 -O1 门槛（需排逃逸）/ C 降 -O2（不建议）；详情页含双路径完整 IR 与用例 → [详情](issue-gh-171.md)
