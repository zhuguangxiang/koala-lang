# Koala 内建调试器设计（`--debug` 模式）

> 状态：步骤 1–6 已实现并回归通过（2026-12-19，lit 714/714 + C 16/16）：
> simple RA + `--debug` 透传、`.klc` 局部名表写/读/加载（`CodeObject.local_names`）、
> 调试器骨架（停 main 首条存活语句 + `c/q/l/bt`）、断点（`b <line>`/`b <file>:<line>`/
> `b <func>`、裸 `b` 列表、`d <n>`/`cl`，断点记录表命中）、单步
> （`s/n/finish`，per-G 请求存于 DebugContext，只在 lineinfo 行事件停；空行重复
> 上一命令跨停止点记忆）、变量查看（`p <名字>`/`p r<i>`/全局 + `frame/up/down`
> 选帧；对象经 `to_str` 重入求值，nil 直印；lit：test_debug_*）。
> 配套编译器修复：167（OP_RET/RET_VOID 附语句 loc，return 行可断点/单步）、
> 168（debug 剖面保留命名局部：const-copy-prop 不转发 let 使用、isel 不把
> 单使用命名局部钉进调用槽）。存量差异见 issues/issue-165、166（暂不处理）。
> 结论先行：**不做 gdb 集成，也不做 JIT 调试**（`--debug` 强制解释器）；
> `koala --debug` 提供内建源码级调试器：pdb 风格命令，Delve 风格停下点
> 显示 `> func() file:line`（函数名还原 `Class.method` 自然写法，gh-135）。
> 编译侧 **opt 保留**，仅把寄存器分配换成「不复用槽位」的 simple RA，
> 配合 `.klc` 局部名表，让命名局部可以按名查看。

## 1. 背景与问题本质

koala 是「寄存器 VM 解释器（`src/runtime/eval.c`）+ Drop Bear 基线 JIT
（自发射 x86-64，匿名 mmap）」的执行模型。外部调试器（gdb）原生只能看到：

- 解释执行时：一个巨大的 C 函数 `_eval_frame` 的 dispatch 循环，
  所有 koala 函数共享同一个 C 栈帧；
- JIT 执行时：匿名可执行内存，无符号、无行表。

所以「调试支持」的本质 = 把 **koala 层的执行状态（源行号、调用帧、局部变量）
映射到调试器理解的概念**。

### 1.1 现成资产

| 资产 | 位置 | 对调试器的意义 |
| --- | --- | --- |
| `CallFrame` 链（`ks->cf`，含 `code/pc/locals/nlocals/tailcalls`） | `include/runtime/vm.h` | 语言级调用栈，JIT 帧也同构建链 |
| `lineinfos`（pc→file:line，按 pc 有序） | `ModuleObject`（`modobj.h:64`），`.klc` `ITEM_LINEINFO` | 源码断点/单步的行表基础 |
| `find_lineinfo`（pc→line 二分）、`print_source_line`（读源文件打印行） | `src/objects/excobj.c:98/145` | 直接复用（需导出） |
| `inline_sites`/`inline_pcs`、`trace_here` 的内联/尾调用展开 | `modobj.h`、`excobj.c:265` | `bt` 的帧展开逻辑 |
| `TValue` 16 字节 `{tag, payload}` 寄存器文件 | `cf->locals` | 局部变量读取只需 slot 偏移 |
| `--no-jit`、`--no-inline`、`--strip-lineinfo` 开关 | `src/runtime/args.c` | debug 剖面的现成开关 |
| `simple_reg_alloc.c`（注释："no any optimization for debug version"） | `src/parser/backend/simple_reg_alloc.c` | 预留的调试分配器雏形，**从未接入管线** |

## 2. 方案演进记录

### 2.1 最初讨论：gdb 支持的两条路线（已放弃）

1. **路线 A：GDB Python 扩展**（CPython `python-gdb.py` 模式）。
   零运行时改动：TValue/Object pretty-printer、`kl-bt` 走 `ks->cf` 链、
   `kl-locals` 读 `cf->locals`、`kl-tasks` 枚举 M-P-G 协程。
   局限：不能 `break foo.kl:12`，单步需要运行时配合。
2. **路线 B：VM 调试钩子 + SIGTRAP 联动 gdb**。
   dispatch 处断点检查，命中 `raise(SIGTRAP)`，gdb 脚本读 `ks->cf` 报告位置；
   单步用临时断点（行变化/帧深比较/返回地址）实现。

**决策**：不需要 gdb 支持，取路线 B 的「VM 钩子」思想，但 stopping/交互
全部由 koala 自己完成——内建 REPL 调试器，无外部依赖。**JIT 调试不做**
（用户决定）：`--debug` 强制 no-jit 全部走解释器，不为 JIT 代码做
符号/行表/变量映射。

### 2.2 局部变量难题：opt 默认开启

第一版方案曾设想「`--debug` = 无优化编译剖面（-O0 -g）」。讨论中指出关键矛盾：
**koala 默认开启 opt**，源码局部变量与 VM 寄存器之间没有稳定映射：

- `koala` 运行 `.kl` 固定以 `koalac --cgen --fusion --tail-call [--inline]`
  编译（`src/koala.c:74`），`--cgen` 隐含 `enable_opt=1`（`koalac.c:234`），
  目前**没有关闭 opt 的开关**；
- opt 的 const/copy-prop、LVN、DCE、SCCP、phi-coalescing 会消除/合并局部变量；
- LSRA 按活跃区间复用槽位（`lsra.c`）；
- 硬在优化代码上追名字 = DWARF location-list 级别的泥潭。

且 **no-opt 管线（非 SSA 路径）目前零测试覆盖**，isel/lsra 对未优化 IR
是否正确未验证——关 opt 的方案风险大。

### 2.3 最终折中：opt 保留，只换寄存器分配

**opt 照样开启，RA 换 simple 算法（每个值独占槽位、全函数不复用）**。
可行性已按代码核实（见 §3）。语义上是「-O2 -g」级体验：活下来的命名局部
按名可查且值正确；被优化消除的局部报「已优化消除」，不显示错值。
改动面小，opt 管线完全不动，避开最大风险。

## 3. 关键代码事实（方案依据）

### 3.1 后端契约：换 RA 不破坏 cgen

1. **cgen 只消费 `val->vreg`**（`cgen.c:939` 起全是 `op->vreg`），
   不依赖 LSRA 的任何其他产物。谁给 vreg 赋值它不关心。
2. **调用实参/结果的固定槽位由 isel 标记，不是 LSRA 决定**：
   - `fixedslot == 1` → `vreg = nlocals + slotindex`（调用区，"next"）；
   - `fixedslot == 2` → `vreg = slotindex`（绝对位置，参数/自尾调用写参）；
   - LSRA 只是照公式填（`lsra.c:384` `klr_fixedslot_alloc`）。
   换分配器不影响调用约定。
3. 参数占据最前的槽位（`KlrParam` 先编号 0..n-1），simple RA 已如此。

### 3.2 现成 simple_reg_alloc 的缺口

`klr_simple_alloc_registers`（`simple_reg_alloc.c:19`）是纯顺序编号器，
**从未被调用**（全仓库无调用点）。直接接入不行，需补三件事：

1. 跳过 `fixedslot` 指令，按 §3.1 公式赋槽（现在它给所有值产指令编号，
   会踩掉调用区）；
2. 分配完更新 `fn->nlocals`（LSRA 在 `lsra.c:292` 做这事）；
3. 256 上限检查：`nlocals + max_call_args <= MAX_REGS`
   （寄存器操作数 8 位，见 `lsra.c:458` 同款检查），超限报编译错误。
   不复用分配下 nlocals = 存活值产指令数；opt 开启时多数临时值已被
   fusion/滑动窗口调用/copy-prop 消除，实际规模可控；大函数超限时报错即可。

### 3.3 解释器钩子位置

- `_eval_frame` 的 `dispatch:`（`eval.c:251`）是唯一取指点，
  `inst = *pc++` 之后当前指令 pc = `(pc - codes) - 1`
  （与 `SAVE_PC` 的 `cf->pc = off - 1` 约定一致，`eval.c:130`）。
- 在此插全局开关门控的检查，关闭时只多一个高度可预测的分支，近零开销。
- 自尾调用 `goto main_loop`（`vm_ops.h:535`）会重新落入 dispatch，钩子不漏。
- `--debug` 运行时强制 no-jit，全部走解释器，绕开 JIT/OSR 复杂度。

### 3.4 局部名现状

`CodeObject` 只有 `nlocals`，`.klc` 不保留局部变量名。
但 irgen 阶段 `OP_IR_LOCAL` 指令自带名字（`klr/insn.c:235`
`new_insn(OP_IR_LOCAL, 0, name)`），simple RA 下其 vreg 即稳定槽位——
名字表在 cgen 时顺手导出即可，无需任何分析。

## 4. 最终设计

### 4.1 编译剖面（`koalac -g`，由 `koala --debug` 透传）

- **opt 主体保留**（prop/LVN/DCE/SCCP 等照常），仅两处 debug 专属调整
  保住命名局部（issue 168，正常剖面字节码不变）：
  - const-copy-prop 不转发 `let` 的使用（否则局部失去使用被 DCE 删除）；
  - isel 不把单使用的命名局部钉进调用槽（`allow_fixedslot` 对命名局部
    返回 0，改走匿名拷贝，命名局部保住独占寄存器）。
- RA 换 simple 算法（§3.2 改造版）：命名局部独占槽位、全函数不复用。
- `koala --debug` 编译时**关掉三个现成开关**（`koala.c compile()` 的 argv，
  零新机制）：
  - 不传 `--inline`：帧 1:1，`bt`/`finish` 不用展开内联；
  - 不传 `--fusion`：少消除命名局部（`let c = x<10; if c` 不再融合掉 c）；
  - 不传 `--tail-call`：帧不复用，单步语义干净。
- 运行时强制 `--no-jit`；保留 lineinfo（与 `--strip-lineinfo` 互斥，报错）。

### 4.2 `.klc` 局部名表

**格式机制核实结论**（`src/common/klc.c`）：

- `.klc` 是**固定顺序的段式格式**（非带类型标签的 TLV）：header（magic `"klc"`
  + version + …）后按硬编码顺序读各段（`read_klc_file`），每段以 count 开头。
- **版本校验目前是注释掉的 TODO**（`check_header`），只查 magic——不存在
  「版本不匹配拒载」问题。
- **已有追加扩展先例**：`inline_sites`/`inline_pcs` 就是后来追加在文件末尾的
  （*"appended at the end: a file written before has none"*）。兼容机制：
  - 新读端 + 旧文件：读到 EOF 时 `fread` 失败、count 保持初始化的 0 → 空段降级；
  - 旧读端 + 新文件：旧读端读完它认识的段就停，尾部多余字节被忽略。
  注意该机制依赖「count 初始化为 0 + `fread` 失败不写缓冲」，实现时加注释说明。

**名表段设计**：

- 新增 `ITEM_LOCAL_NAME`（=14，`ITEM_MAX`→15），照 inline 先例**追加在
  `inline_pcs` 之后**，uint32 count 前缀。兼容机制与 inline 相同：旧文件
  此处已是 EOF，count 保持初始化的 0（fread 失败不写缓冲）→ 空段降级；
  读端注释显式写明该约定（用户决定：不引入段标签）。
- 扁平条目 `{code_index, name_index, slot}`：函数用 `ITEM_CODE` 下标关联
  （0 基，`mo->funcs` 稠密同序），名字用 `ITEM_CONST` 字符串池，
  slot 为寄存器号（uint16，用户确认够用）。
- **无条件发射**（非 debug 编译写 count=0），保持新文件结构一致；
  条目仅在 `-g` 时填充（`-g` 隐含 simple RA；LSRA 的 vreg 复用，名字映射不可信）。
- 条目来源：参数名 + 存活的非 fixedslot `OP_IR_LOCAL`（名字为空的不导出）。
- 旧文件读不到名表 → 调试器降级为 `p r<i>` 寄存器号显示；
  名字不在表中 = 被优化消除，调试器明确提示，不显示错值。
- 字节码本身不变：RA 只改 vreg 编号，`KlcCode` 已有 `nlocals`/`max_call_args`；
  断点/单步/bt 只依赖现有 `ITEM_LINEINFO`。

### 4.3 运行时调试器（新文件 `src/runtime/debug.c` + `include/runtime/debug.h`）

> v1 C 实现。命令循环与命令处理在 v2 中迁移到 Koala（`libs/koala/kldb`，见 §10）；
> 本节描述的钩子、锁、断点/步进机制在 v2 中保留于 C。

- 全局 `kl_debug_on`（默认 0）。dispatch 处：

  ```c
  if (__builtin_expect(kl_debug_on, 0)) {
      cf->pc = (uint32_t)(pc - codes) - 1;
      kl_debug_at_insn(ks, cf);
  }
  ```

- 全部调试器状态集中在 debug.c 内的全局 `DebugContext`（状态机、重入
  标志、全局锁、断点记录表、per-G 步进请求表、GC 死亡通知队列、上一
  命令缓冲）；`ModuleObject`/`KoalaState` 不含任何调试器字段。
- `kl_debug_at_insn`：每条指令持锁检测（仅 debug 剖面，性能不敏感），
  断点记录命中或单步条件满足 → 进入命令循环（fgets stdin），否则返回。
  取锁经 `dbg_lock_acquire`：trylock 短自旋，长等待进 GC 安全点再阻塞
  取锁（gh-143，避免等锁线程拖死 stop-the-world）。
- 断点：`b <line>` / `b <file>:<line>` / `b <func>` 经 lineinfos 反查 pc，
  记录 (module, pc) 是唯一事实来源，锁内扫描命中。`b <file>:<line>` 与
  `b <func>` 全局搜索：先搜当前帧所在模块，未命中再按注册顺序遍历其余
  已加载模块（首命中生效，输出含全路径；issue 173）。
- 模块限定断点（精确搜索，无全局回退；issue 175）：
  - `b <module>:<func>`：只在该模块内解析函数，如 `b pkg_with:make`、
    `b test_pkg/pkg_with:make`；
  - `b <module>:<line>`：只在该模块的 lineinfos 内按行号解析（不限文件
    名）；`<file>:<line>` 未命中时也会回退尝试把 lhs 当模块名；
  - 模块名匹配：完整路径精确优先，否则按 `/` 边界的唯一路径后缀
    （`pkg_with` → `test_pkg/pkg_with`）；后缀歧义时列出候选并拒绝设置；
  - 报错：`module not found: '<m>'` / `function not found: '<f>' in
    module '<m>'` / `no line <n> in module '<m>'`。
  - 方法断点（issue 176）：三种写法等价——mangled 名 `b Res$use`、点号
    `b Res.use` / `b pkg_with:Res.use`（翻译为 `Class$method` 精确匹配）、
    裸方法名 `b use` / `b pkg_with:use`（按 mangled 名最后一个 `$` 后的
    后缀匹配）；精确函数名优先于方法后缀，跨类同名方法按全局首命中。
  - lit：`test_debug_cross_module.kl`。
- 单步语义：
  - `s`（step）：行号变化即停（步入）；
  - `n`（next）：行号变化且帧深 <= 当前（步过）；
  - `finish`：运行到当前帧返回（在 `cf->back` 帧的返回 pc 下临时断点）。
- 停下点在指令边界；调用打印助手（`kl_to_str` 等）前把 `ks->stack_top`
  校准到 `cf->locals + nlocals`，保证 GC 扫描范围一致。
- 调试器内部求值置重入保护（`in_eval` + 求值线程 `eval_tid`）：仅求值所在
  线程的钩子快返回（`p` 触发的 `to_str` 也是 koala 代码，会重入解释器；
  求值中若发生 yield，同线程被调度的其他 G 也不能阻塞在本线程已持有的锁上）；
  其他线程的 G 照常取锁阻塞，求值期间程序保持冻结（issue 169）。
- 断点检查路径不分配内存、不触发 GC；命令处理路径可以分配。

### 4.4 协程（M-P-G）处理

v1 用一把全局调试互斥锁：停下的 G 拥有提示符，其他 G 到钩子处阻塞等 `c`。
语义简单安全；`bt` 只显示当前 G 的帧。

步进请求按 G 指针在上下文表中查找；G 被 GC 回收时 `kl_debug_g_free` 只在
独立短锁下短暂入队（绝不阻塞于提示符长期持有的调试锁，也避免 `p` 求值
期间同线程 GC 重入死锁），下一次钩子入口先排空队列、剔除其步进条目——
这也保证复用同地址的新 G 不会继承旧请求。

多协程已支持的行为（lit：`test_debug_co.kl`，`KOALA_THREADS=1/4` 双 RUN）：

- 断点全局生效（module+pc），任意协程命中即停，先到达的 G 拥有提示符；
- 停住期间所有其他 G 冻结（stop-the-world），`c` 后统一放行；`p` 求值期间
  其他线程的 G 同样冻结（issue 169）；
- `s/n/finish` 请求按 G 隔离，并发协程之间不会互相消费步进请求；
- `bt`/`p`/`l` 作用于停住协程自己的栈与局部（spawn 出的 G 以被调函数为底帧）。

**v1 边界（v2 计划补齐前三项，见 §10.4；non-stop 不做）**：

- 提示符不标识停住的是哪个协程（无 G 编号 / Task id 显示）；
- 无「列出所有存活协程 / 查看·切换到其他 G 的栈」命令（`kl-tasks` 式枚举
  `TaskStruct.all` 留待后续）；
- 不支持按 G 限定的断点（「只在某个协程里断」）；
- 停住是全局冻结，没有 non-stop 模式（只停当前 G、其余继续跑）。

**已知限制**：`p` 求值执行的 koala 代码若 spawn 新协程并**等待其结果**
（get/join），新 G 会在钩子处阻塞等锁、求值永远等不到结果（死锁）；
求值中 yield 后同线程被调度的 G 也只能放行（不能阻塞本线程已持有的锁）。
调试时不要在 `to_str` 里做跨协程同步。

### 4.5 REPL 命令集（v1；v2 增强命令见 §10.3）

| 命令 | 语义 |
| --- | --- |
| `b <line>` / `b <file>:<line>` / `b <func>` | 断点（全局搜索） |
| `b <module>:<func>` / `b <module>:<line>` | 模块限定断点（精确搜索） |
| `d <n>` / `cl` | 删除/清空断点 |
| `c` | 继续到下一断点 |
| `s` / `n` / `finish` | 步入 / 步过 / 运行到当前帧返回 |
| `bt` / `frame N` / `up` / `down` | koala 调用栈与帧切换 |
| `p <名字>` / `p r<i>` / `p <global>` | 打印局部（名表）/寄存器/全局值 |
| `p <obj>.<field>[.<field>...]` | 沿字段链取值（运行时类型成员表，见 §5.6） |
| `l` | 列出当前行附近源码 |
| `q` | 退出 |

启动形态：`koala --debug foo.kl` 在 `main` 第一条语句处停下，
终端出现 `(kldb)` 提示符。

## 5. 语义取舍与边界（如实声明）

opt 照开 + 不复用 RA，得到的是「**-O2 -g**」级体验：

1. **活下来的命名局部**：独占槽位、全函数稳定 → `p x` 值正确。
2. **命名局部默认保留**（issue 168）：debug 剖面下 const-copy-prop 不转发
   `let` 使用、isel 不把命名局部钉进调用槽，故 `let y = x + 1` 这类标量
   局部也按名可查。仅**真正无使用**的局部被 DCE 删除（如 `let unused = 42`
   从不读取），名字表里没有，调试器报「变量已被优化消除」，不显示错值。
3. **死存储滞后**：`x = 1; x = 2; print(x)` 中若 `x = 1` 被优化掉，
   两条赋值之间停下时 x 的值可能滞后（经典 -O2 问题，可接受）。
4. **stdlib / 导入的 `.klc` 是预编译优化产物**：`bt` 有行号、可按
   file:line 断点（行粒度），但无局部名表——等同调试优化过的 C 库。
   只有以 `--debug` 编译的用户代码获得完整语义。
5. 关 inline/fusion/tail-call 后帧 1:1、行粒度干净，但 debug 模式
   性能低于正常模式——调试场景可接受。
6. **字段查看**（issue-gh-138）：`p obj.field[.field...]` 沿字段链取值。
   基名按局部/全局解析，随后每一级经运行时类型成员表
   （`TypeObject.members` 名字 → `FieldObject.index` → 实例 `fields[index]`）
   读取——用的是运行时元数据而非调试信息，故 opt 之后仍可用。方法体内
   裸名若不是局部/全局，回退到 `self.<名字>`（与语言隐式 self 访问一致），
   显示为 `self.x = ...` 以区别于局部；优先级 局部 > 全局 > self 字段。
   报错细化：缺字段报 `no field 'z' on Point`，基名非对象报
   `'n' is not an object`，仅真正的裸名缺失才提示 `(optimized away?)`。

## 6. 受影响文件

| 文件 | 改动 |
| --- | --- |
| `src/parser/backend/simple_reg_alloc.c` | 改造：fixedslot 公式、nlocals 统计、256 检查 |
| `src/parser/irgen.c` / `src/parser/klr/insn.c` / `include/parser/ir.h` | issue 167：`klr_build_ret`/`ret_void` 返回指令，`build_return`/`emit_ir_return`/lambda 附语句 loc |
| `src/parser/opt/const_copy_prop.c` / `src/parser/backend/isel.c` | issue 168：debug 剖面保留命名局部（不转发 let 使用、不钉调用槽） |
| `src/parser/koalac.c` | 新选项 `-g`（调试信息，隐含 simple RA，不暴露 `--simple-ra`）；接入管线（替代 `kl_do_lsra`） |
| `include/parser/cmd.h` | `CompileOptions` 加 `enable_simple_ra`/`enable_debug_info` |
| `include/args.h` + `src/runtime/args.c` | koala 新选项 `--debug` |
| `src/koala.c` | `--debug` 透传 `-g`，关 inline/fusion/tail-call，强制 no-jit |
| `include/common/klc.h` + `src/common/klc.c` | 新 ITEM_LOCAL_NAME |
| `src/parser/write_klc.c` / `read_klc.c` / `src/runtime/load_module.c` | 名表写/读/加载 |
| `include/runtime/debug.h` + `src/runtime/debug.c`（新增） | 调试器主体（钩子、断点、REPL） |
| `src/runtime/eval.c` | dispatch 钩子（约 5 行） |
| `src/objects/excobj.c` | 导出 `find_lineinfo` / `print_source_line` |
| `src/CMakeLists.txt` | 编入 debug.c |
| `test/test-run/test_debug_*.kl`（新增） | lit 回归 |

v2 新增受影响文件见 §10.6。

## 7. 实施步骤（每步编译 + 回归通过后进入下一步）

1. **simple RA + 透传**：改造 `simple_reg_alloc.c` 并接入
   `koalac -g`；`koala --debug` 透传 + 关 inline/fusion/tail-call
   + 强制 no-jit；用现有 test-run 子集以 `--debug` 跑通验证正确性
   （重点：调用区布局、参数槽、256 上限、深递归）。
2. **`.klc` 局部名表**：write/read/load + 版本兼容（旧文件降级）。
3. **调试器骨架**：停 main 首行 + `c/q/l/bt`。
4. **断点**：`b/d/cl` + 命中停止。
5. **单步**：`s/n/finish`。
6. **变量查看**（2026-12-19 完成）：`p <名字>`/`p r<i>`/全局 + `frame/up/down`
   选帧；对象 `to_str` 重入求值、nil 直印、异常清栈续跑。配套修 issue 167
   （RET 附 loc）、168（保留命名局部）。

每步遵循小步骤规范：无问题回答 "no problem, all pass"；有问题停下报告。

## 8. 测试策略

- lit 用例用管道喂命令 + filecheck 断言输出，例如：

  ```
  // RUN: printf 'b 5\nc\np x\nq\n' | koala --debug %s | filecheck %s
  ```

- 输出格式必须确定（帧号、行号、值格式固定），供 filecheck 匹配。
- 步骤 1 的验证：现有 test-run 用例集分别以正常模式与 `--debug` 运行，
  输出逐一对比（语义必须一致，只有性能差异）。
- 全量回归：`./build-debug.sh` + `./test-debug.sh` / `./test-release.sh`
  / `./test-asan.sh`（耗时命令后台执行轮询日志）。

## 9. 风险与开放问题

1. **simple RA 与 isel 约定的隐性耦合**：步骤 1 重点验证滑动窗口调用、
   方法 self 参数、跨模块调用、尾调用关闭后的 RET 路径。
2. **256 槽位上限**：不复用分配下大函数可能超限；报清晰编译错误，
   提示该函数不适合 debug 编译（后续可考虑「命名局部独占 + 匿名临时复用」
   的混合分配缓解）。
3. **`.klc` 格式版本**：新 ITEM 的兼容策略需与现有版本机制对齐
   （参考 issue-163 对字节码格式变更的讨论）。
4. **调试器内求值的 GC/重入安全**：`p` 调用 `kl_to_str` 可能执行 koala
   `fmt` 代码；重入保护 + stack_top 校准是正确性关键，需专门用例。
   重入保护按求值线程判定（issue 169）：其他线程求值期间保持冻结；
   求值代码跨协程同步会死锁（§4.4 已知限制）。
5. **协程多 G**：v1 全局调试锁语义简单，但一个 G 停住会冻结所有 G；
   调试并发程序时需注意（文档已声明）。
6. **stdin 被程序占用**：程序自身读 stdin 时与 REPL 冲突；v1 声明限制，
   后续可考虑 `--debug-tty=<path>` 分离调试通道。

## 10. kldb v2：Koala 实现（`libs/koala/kldb`，gh-141）

> 状态：方案已定，第 1 步调研完成（2026-12-20），实施未开始。
> 跟踪：[gh#141](https://github.com/zhuguangxiang/koala-lang/issues/141)。
> 目标：主循环从 C 迁到 Koala；原语与主循环合并为一个模块 `kldb`；
> 增强命令行（readline/历史/补全/help/条件断点/set 等）并支持协程。
> 约束：C 代码**只新增不删改**，`dbg_cmd_loop` 保留作后备
> （kldb 包加载失败时退化为 c/q 极简循环 + 警告）；
> 输出格式与 v1 兼容，现有 `test_debug_*` lit 零修改通过。
> 本轮不做 non-stop 模式（只停当前 G 其余续跑，破坏全局锁模型）。

### 10.1 架构：C 只做机制，Koala 做策略

```
eval.c dispatch 钩子 → debug.c 命中判定（持锁）
    → 调用 Koala 回调 kldb.on_stop（复用 in_eval + eval_tid 重入保护）
        → Koala 主循环：readline / 解析 / 命令表分派
            → @native 原语读写调试状态
        → 返回动作码 continue/step/next/finish/quit，由 C 落实
```

- C 侧保留：钩子、`DebugContext`、全局锁、断点表、per-G 步进表、GC 死亡队列。
- C 侧新增（不删现有逻辑）：`kl_dbg_register`（回调注册）、`kl_dbg_*` 原语
  导出（声明进 `include/runtime/debug.h`）、回调期间 yield 保护（当前 G
  在回调中 yield 即报错并退回后备循环，防止冻结语义被悄悄破坏）。
- 启动：`koala --debug` 在 main 之前 import `koala/kldb`；kldb 加载时
  `register(on_stop)`。回调运行期间沿用 issue 169 的求值线程重入保护，
  调试器自己的 Koala 代码不会被再次调试。
- `bt`/`frames()` 必须过滤调试器自身的帧（回调帧及其下方），否则栈里
  会出现调试器代码。

### 10.2 `kldb` 包结构与原语

**绑定方式（第 3 步落地，2026-12-20）**：不单独编译 shim 共享库，而是用
`link "koala"`（与 `std/sys`、`std/os` 等包一致）——加载器 `dlopen(NULL)`
取主程序，按包名末段解析 `kldb_native_lib_init` 符号。该函数定义在
`src/runtime/debug.c`（`KOALA_EXPORT`，随 `-rdynamic` 导出），把包内
`@native` 声明薄转发到 `kl_dbg_*`。好处：原语与机制同处一个编译单元，
无跨库符号解析，也天然规避 pgo 剖面 `-fvisibility=hidden` 对 native 包
的影响。readline 依赖留到第 4 步交互增强时再加。

当前文件（第 3 步，v1 命令集对齐，单文件实现）：

| 文件 | 职责 |
| --- | --- |
| `__pkg__.toml` | `name = "koala/kldb"`，`dependencies = []`（readline 待第 4 步） |
| `__kldb__.kl` | `link "koala"` + 原语 `@native` 声明（包内私有）+ `on_stop` 主循环 + 模块 init `register(on_stop)` |

第 4 步起按需拆分（规划，尚未落地）：

| 文件 | 职责 |
| --- | --- |
| `repl.kl` | 主循环：readline 行编辑、历史、空行重复上一 s/n/finish（pdb 风格） |
| `commands.kl` | 表驱动命令（名字/别名/帮助/处理函数），取代 strcmp 链 |
| `parser.kl` | 分词 + 断点规格解析 |
| `completer.kl` | 补全：命令名/局部名/模块名/函数名 |
| `format.kl` | 输出格式统一，保持 lit 可匹配 |

第 3 步实现要点（踩坑记录）：

- **回调帧必须避开停住帧的 out-arg 区**：`dbg_run_callback` 把
  `ks->stack_top` 校准到 `cf->locals + cf->nlocals + cf->code->max_call_args`
  （而非仅 `+ nlocals`）。停止点可能落在参数已暂存到 out-arg 区的 call
  指令上，回调帧若压在 `locals + nlocals` 会覆盖这些暂存参数，续跑后该
  call 读到垃圾值（`OP_INT_ADD` 断言崩溃）。`dbg_print_value` 同理修正。
- **`in_eval` 嵌套保存/恢复**：`dbg_print_value` 在回调内被嵌套调用，
  其重入保护改为 save/restore 而非清零，否则清零后钩子重入会在
  `dbg.lock`（非递归）上自死锁。
- **C/Koala 输出顺序**：C 侧 `printf` 走 stdio 缓冲，Koala `printf` 直写
  fd 1 并 flush；管道场景需在每个原语末尾及回调入口 `fflush(stdout)`，
  保证 `(kldb)` 提示符与 C 报告交错顺序与 v1 一致。
- **`bt` 过滤调试器帧**：`kl_dbg_backtrace` 从 `dbg.stop_cf`（停住的程序
  帧）起算，而非 `ks->cf`（含回调帧），栈里不出现 kldb 代码。
- Koala 无 `for (;;)`，用 `while true`；字符串转整数用 `s.to_int_or(-1)`。

原语（只在停住期间有效）：

| 原语 | 说明 |
| --- | --- |
| `frames()` | 帧列表（模块/函数/文件/行号），过滤调试器帧 |
| `locals(fi)` / `lookup(fi, name)` / `field_chain(...)` | 复用 `dbg_find_name` / `dbg_walk_fields` |
| `set_value(fi, name, val)` | `set` 命令（gh-139） |
| `break_add(spec) -> id` / `break_del` / `break_list` / `break_enable` | 复用 `dbg_resolve_bp` / `dbg_find_module` |
| `source_line(file, n)` | 读源码行 |
| `task_id()` / `tasks()` / `frames_of(g)` | 协程标识/枚举/取栈（§10.4） |
| `register(fn)` | 注册停止回调 |

**第 1 步调研结论（2026-12-20，已核实）**：

1. **readline 读输入不让出协程**：`tty.kl` 的 `read_byte()` →
   `sys.stdin.read_byte()` → `src/modules/os.c` `raw_reader_read`，
   同步 `read()` 系统调用（EINTR 重试 + `kl_enter_safepoint` 包裹），
   不 park、不 yield——停住的 G 持锁读命令期间不会被切走，冻结语义可保。
   已确认并修复（gh-143）：阻塞在 `dbg.lock` 的其他线程原先未进安全点，
   提示符分配触发 GC 后 `gc_wait_stopped` 凑不齐人数 → 三角死锁（提示符等
   GC、GC 等该线程进安全点、该线程等提示符持有的锁）。现 `dbg_lock_acquire`
   先 trylock 短自旋，长等待才 `kl_enter_safepoint` 包裹阻塞取锁（取锁后
   `kl_leave_safepoint`），等锁线程计入安全点；`test_debug_v2_gc.kl`
   （T4/T1）锁定。v1 fgets 无安全点会拖住 GC 到输入一行，属遗留、随循环
   迁移 Koala 消除。
2. **native 符号可见性成立**：debug/release 剖面无 `-fvisibility=hidden`
   （仅 pgo1/pgo2 有），`koala_out` 链接带 `-rdynamic`（src/CMakeLists.txt），
   `nm -D` 实测可执行文件导出 `kl_debug_at_insn` / `kl_call_code`。
   第 3 步据此选用更简的 `link "koala"` 内建绑定（见上），连 shim 共享库
   都省去，pgo 剖面 hidden 对 native 包的影响也随之规避。

### 10.3 命令行增强

| 类别 | 内容 |
| --- | --- |
| 交互 | readline 行编辑、历史（`~/.kldb_history`）、Tab 补全、`help [cmd]`、命令前缀唯一匹配（`fin`→`finish`）、`alias` |
| 断点 | `b <spec> if <cond>` 条件断点、`tbreak` 临时断点、`enable`/`disable <n>`、`ignore <n> <count>`、`info break`（含命中数） |
| 查看 | `info locals/args/frame`、`display <expr>`（每次停住自动打印）、`l <n>`/`l <file>:<n>`、`set <名字>=<值>`（gh-139，`p` 保持只读） |
| 协程 | 提示符 `(kldb g3)`、`info tasks`、`task <id>`（§10.4） |
| 脚本 | `source <file>`、`--debug-cmds=<file>`、`--debug-tty=<path>` |
| 兼容 | v1 全部命令名与输出格式不变 |

非 TTY（管道喂命令）时 readline 自动退化为逐行读、无回显
（`Terminal.is_interactive()` 已区分），保证 lit 输出确定。

### 10.4 协程处理

1. **冻结前提**：kldb 读命令必须同步阻塞、绝不 yield（已核实，§10.2）。
   若回调期间当前 G yield，同线程其他 G 会被 `in_eval` 快返回放行，
   stop-the-world 被破坏——C 侧 yield 保护兜底：报错并退回后备循环。
2. **协程标识**：原语 `task_id()` 按 G 首次进入调试器顺序分配稳定编号，
   存 C 侧上下文表，GC 回收复用 `kl_debug_g_free` 死亡队列剔除（同地址
   新 G 不继承旧编号）。不用 `co.current()`（返回 Task 对象会重入调度器）。
3. **枚举/切换**：`info tasks` 列出存活 G（编号/状态 running·parked·stopped/
   当前函数:行号），此时所有 G 已冻结，只读遍历安全；`task <id>` 只读切换
   查看对象（`bt`/`p`/`l`/`frame` 作用于该 G），`task` 回到停住 G。
   `s`/`n`/`finish` 恒作用停住 G（同 v1「选帧不影响步进」规则）。
4. **按 G 断点**：`b <spec> task <id>`，断点记录加 G 过滤字段，命中检查
   仅指针比较、不分配内存，不破坏检查路径无分配约束。
5. **lit**：`KOALA_THREADS=1/4` 双 RUN；冻结用例（A 停住时 B 的计数器
   不得前进）。
6. 已知死锁限制不变：`p`/`set` 求值中跨协程等待结果会死锁（§4.4）。

### 10.5 实施步骤（每步 `./build-debug.sh` + `./test-debug.sh` + `test_debug_*` 通过再进下一步）

1. ~~调研~~（已完成，结论见 §10.2）。
2. C 侧只新增：回调注册、原语导出、yield 保护；`dbg_cmd_loop` 留后备。
3. `libs/koala/kldb` 与 v1 命令集对齐，现有 lit 零修改通过；成为默认路径。
4. 交互增强：readline、历史、补全、help、前缀匹配、alias。
   - 4a 已落地（2026-12-20）：`help [cmd]`、命令前缀唯一匹配（`fin`→`finish`，
     歧义如 `f` 报 `ambiguous command`）、`alias`/`unalias`（全行展开、带参追加、
     循环展开上限 10）。纯 Koala 增量，精确命令名优先，v1 输出不变；
     新增 `test_debug_v2_cmd.kl`，全量 728/728 + C 16/16。
   - 4b 已落地（2026-12-20）：仅真终端（`isatty(0)&&isatty(1)` 且 TERM 可编辑）
     接 `readline.input`，行编辑 + 历史 `~/.kldb_history`（关 auto_history 手动
     去重、quit/EOF 落盘）+ Tab 补全命令名/别名（`parse_and_bind("tab: complete")`，
     `_CmdCompleter`）。管道仍走 raw `_read_line`：255 上限/EOF/不偷 stdin/冻结
     不变，lit 零修改。readline 经 `sys.stdin`（BufReader over RawReader(0)）阻塞
     读、不 yield，pty 实测无 yield 回退。局部名/模块:函数补全需 `locals()` 原语，
     随第 5 项。全量 728/728 + C 16/16。
5. 断点与查看增强：条件断点、tbreak、enable/disable、display、info 系列、
   `set`（关闭 gh-139）。
   - 5a 已落地（2026-12-20）：断点管理 `enable [n]`/`disable [n]`（bare=全部，
     成功静默、无此断点报错）、`ignore <n> <count>`（跳过接下来 count 次命中，
     被跳过的命中仍计数）、`tbreak <spec>`（临时断点，首次命中即停并删除，编号
     不复用）、`info break`（`b` 列表 + enabled/disabled、temporary、ignore 剩余、
     命中数）。`Breakpoint` 记录增 `enabled`/`ignore`/`temporary` 字段；命中检查
     跳过禁用、递减 ignore、临时断点命中即静默删除（抽 `dbg_remove_bp` 助手，`d`
     复用）。C 原语 `break_enable/disable/ignore/tbreak/info`，v1 后备循环同步
     接入。新增 `test_debug_v2_break.kl`，全量 730/730 + C 16/16。条件断点
     `if <cond>` 留 5b。
   - 5c 已落地（2026-12-20）：查看增强 `info locals`/`info args`（按参数槽
     分流：`co->nargs` + 方法 implicit self，槽 `[0,nparams)` 为参数、其余为
     局部，值走 `p` 的 SLOT_FMT 协议）、`info frame`（帧号/函数/位置，并经
     `locals()` 列出局部名）、`l <n>`/`l <file>:<n>`（抽 `dbg_list_source_at`
     按中心行列表，`<file>` 按 `/` 后缀在选帧模块内解析，bare `l` 不变）、
     `locals()` 原语（返回 `list[str]`，`kl_gc_protect` 影子栈护根，供 5e
     局部名补全）。C 原语 `info_locals/args/frame`、`list_arg`、`locals`，
     v1 后备循环同步接入。新增 `test_debug_v2_info.kl`/`test_debug_v2_list.kl`，
     全量 732/732 + C 16/16。`display <expr>`、`set`（5d）、局部名补全（5e）
     均暂缓（用户 2026-12-20 决定）。
6. 协程：提示符 ID、`info tasks`、`task <id>`、按 G 断点 + 冻结 lit。
   （暂缓，用户 2026-12-20 决定；P2 输入加固 R2/R3——`kldb.read_byte()` 原语 +
   `_KldbTerminal` 统一管道/交互——与 P3 A′ 架构决策文档见 gh-141 跟踪。）
7. 脚本与 tty：`source`、`--debug-cmds`、`--debug-tty`。

每步新增 `test/test-run/test_debug_v2_*.kl`；遵循小步骤规范。

### 10.6 v2 受影响文件

| 文件 | 改动 |
| --- | --- |
| `include/runtime/debug.h` + `src/runtime/debug.c` | 只新增：`kl_dbg_register` / `kl_dbg_*` 原语、yield 保护；现有逻辑不删 |
| `src/koala.c` | `--debug` 时 import `koala/kldb` 并注册回调；新增 `--debug-cmds` / `--debug-tty`（第 7 步） |
| `libs/koala/kldb/*`（新增包） | 主循环 + 命令 + 原语声明 + shim（§10.2 表） |
| `test/test-run/test_debug_v2_*.kl`（新增） | lit 回归 |
