# 150. 协程 / JIT / GC 配置统一为 CLI 选项 + 环境变量双设置

← 返回 [问题列表](issues.summary.md)

- [ ] 已盘点全部 19 项配置（JIT 8 / GC 3 / 协程线程 8）：环境变量齐全，CLI 仅 `--no-jit` 与 `--fast-exit`，完整双设置仅 fast-exit 一项
- [ ] CLI 命名风格待用户确认（A 成对开关 / B 统一 `--xxx=<值>` / C 仅常用项）
- [ ] 待实现：补 17 项 CLI，统一优先级 CLI > env > 默认，帮助文本同步

---

### 详细描述

<details>
<summary><b>📌 背景与现状</b></summary>

- 运行期配置目前几乎全部走环境变量（`getenv`），CLI 只有 `--no-jit`
  （`src/runtime/args.c`，且与 `KOALA_JIT` 是 **AND** 关系而非覆盖）和
  `--fast-exit`（2026-12-08 刚改为唯一开关、默认全 0）。
- 目标：协程 / JIT / GC 相关配置全部支持 **CLI 选项 + 环境变量双设置**，
  优先级统一为 **CLI > env > 默认**（与 fast-exit 一致）。
- 盘点口径：`grep getenv src include`，共 19 项属协程 / JIT / GC；
  `KOALA_PATH` / `KOALA_HOME`（模块搜索）、`KOALA_LOG_LEVEL` / `KOALA_LOG`
  （日志）不在本 issue 范围。

</details>

<details>
<summary><b>📋 配置项全清单（19 项）</b></summary>

**JIT（8 项，`src/jit/jit.c`）**

| 配置 | 环境变量 | 现有 CLI | 默认值 |
|---|---|---|---|
| JIT 总开关 | `KOALA_JIT=0/1` | `--no-jit`（仅关，AND 语义） | 开 |
| 热点编译阈值 | `KOALA_JIT_THRESHOLD=n` | ✗ | 1 |
| 编译/bail 跟踪 | `KOALA_JIT_TRACE=0/1` | ✗ | 关 |
| 编译统计（退出打印 stderr） | `KOALA_JIT_STATS=0/1` | ✗ | 关 |
| 代码 arena chunk 大小 | `KOALA_JIT_CODE_CHUNK=字节` | ✗ | 1M |
| 写回寄存器缓存 | `KOALA_JIT_REGCACHE=0/1` | ✗ | 开 |
| 缓存一致性校验（ud2 陷阱） | `KOALA_JIT_CHECK_CACHE=0/1` | ✗ | 关 |
| 写回策略 | `KOALA_JIT_WB=wb/wt` | ✗ | wb |

**GC（3 项，`src/runtime/gc.c`、`src/modules/gc.c`、`src/runtime/vm.c`）**

| 配置 | 环境变量 | 现有 CLI | 默认值 |
|---|---|---|---|
| 堆上限（触发 GC） | `KOALA_GC_MAX=n[K/M/G]` | ✗ | 1G（`GC_DEFAULT_MAX_SIZE`；最小触发 `GC_MIN_TRIGGER` 8M 为固定常量，不可配） |
| GC 调试标志 | `KOALA_GC_DEBUG=stats,free` | ✗ | 关 |
| 退出跳过逐对象释放 | `KOALA_FAST_EXIT=0/1` | `--fast-exit` ✅ | 关（所有构建） |

**协程 / 线程（8 项，`src/runtime/co/co_stack.c`、`vm.c`、`co/co_p.c`）**

| 配置 | 环境变量 | 现有 CLI | 默认值 |
|---|---|---|---|
| P（线程）数 | `KOALA_THREADS=n` | ✗ | 1（合法 1..256，`KL_MAX_PROCS`） |
| 任务 C 栈大小 | `KOALA_CO_CSTACK=n[K/M/G]` | ✗ | 512K |
| 主 G C 栈大小 | `KOALA_MAIN_CSTACK=n[K/M/G]` | ✗ | 8M |
| C 栈警戒余量 | `KOALA_CO_CMARGIN=n[K/M/G]` | ✗ | 64K（≥ c_size 时折半） |
| VM 栈大小 | `KOALA_CO_VMSTACK=n[K/M/G]` | ✗ | 2M |
| 栈 guard 页 | `KOALA_CO_GUARD=0/1` | ✗ | 开 |
| 空闲栈池上限 | `KOALA_CO_POOL=n` | ✗ | 256（负数归 0） |
| 协程统计（退出打印 stderr） | `KOALA_CO_STATS`（存在即开） | ✗ | 关 |

</details>

<details>
<summary><b>🔍 实现要点与坑</b></summary>

- **消费点分散**：jit.c 各开关为 `static int cached` 首次调用缓存；
  `kl_g_config()`（co_stack.c）一次性读 6 个 env；`nthreads_config()`（vm.c）、
  `gc_init()`（gc.c）、`gc_debug_init()`（modules/gc.c）、`kl_p_abandon()`
  （co_p.c，CO_STATS）各读各的。CLI 值须在 `kl_parse_args` 后就绪
  （现状满足：解析先于 `koala_initialize`）。
- **`kl_jit_enabled` 语义变更**：现为 `!disable_jit && env!='0'`（AND）；
  双设置后应为 CLI 显式值优先，env 次之。`--no-jit` 保留兼容。
- **`KOALA_CO_STATS` 是存在性开关**（`getenv` 非 NULL 即开，`0` 也开），
  与其他 0/1 开关不一致，实现时宜统一为 0/1 语义（记录行为变化）。
- **尺寸解析复用**：co_stack.c `co_parse_size`（K/M/G，0 回退默认）与
  gc.c `gc_parse_size`（非法即 panic）语义不同，CLI 解析需选定一致口径。
- **布尔 CLI 风格待定**（见修复方案）：成对 `--xxx/--no-xxx` 选项数翻倍；
  统一 `--xxx=0/1` 选项少且可双向覆盖 env。
- 帮助文本（`print_usage`）需同步；`test/parse_args.test` 有 CLI 行为
  测试，新增选项应补对应用例。

</details>

---

### 修复方案

<details>
<summary><b>🛠 候选命名风格（待用户确认）</b></summary>

- [ ] **A. 成对开关**：布尔 `--jit-trace` / `--no-jit-trace`，数值
  `--jit-threshold=N`（与现有 `--no-jit` 一致，选项数多）
- [ ] **B. 统一 `--xxx=<值>`**：布尔也写 `--jit-trace=1/0`、`--co-guard=0`，
  数值 `--threads=N`（选项少、可双向覆盖 env，保留 `--no-jit` 兼容）
- [ ] **C. 仅常用项**：`--threads`、`--gc-max`、`--jit-threshold`、
  `--jit=0/1`、四个栈大小、`--co-pool` 加 CLI；trace/stats/check-cache
  等调试开关保留仅 env

</details>

<details>
<summary><b>📋 实施步骤（风格确认后）</b></summary>

- [ ] `include/args.h`：`KoalaOptions` 增加字段（需双向覆盖 env 的选项用
  -1 未设三态；仅开启型开关用普通 0/1，如 `fast_exit`）
- [ ] `src/runtime/args.c`：long_opts 表 + case 分支 + 帮助文本
- [ ] 各消费点改为「CLI 显式值 > env > 默认」：`src/jit/jit.c`（8 项）、
  `src/runtime/gc.c`（GC_MAX）、`src/modules/gc.c`（GC_DEBUG）、
  `src/runtime/co/co_stack.c`（6 项）、`src/runtime/vm.c`（THREADS）、
  `src/runtime/co/co_p.c`（CO_STATS）
- [ ] `test/parse_args.test` 补 CLI/env 优先级用例；全量回归
  （debug / release / ASan 忽略 issue-147）
- [ ] 文档同步（README / docs 中 env 说明处）

</details>
