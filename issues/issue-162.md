# 162. JIT GET_FIELD/SET_FIELD 等 op 寄存器缓存感知（P5）

← 返回 [问题列表](issues.summary.md)

- [x] `GET_FIELD`/`SET_FIELD` 缓存感知：field 密集 bench **1.77×**（261→147 ms），热循环代码 **−20%**（1471→1170 B），对象寄存器被 promote
- [x] `GLOBAL_GET`/`GLOBAL_SET`、`REF_EQ_NULL`/`REF_NE_NULL`、`UPCAST_INTF` 缓存感知：global 密集 bench **1.69×**（97→57 ms）
- [x] `NIL_CHECK` 缓存感知：仿 `emit_div_rrr` 的「raise 死胡同、单活路径」范式
- [x] 三套回归全过：Release / Debug / ASAN lit 各 701/701 + ctest 16/16（含 `KOALA_JIT_CHECK_CACHE=1`、`c_gc`）；tak/fib/ack 无回归
- [ ] `MOVE_TRUE` 暂缓：op 内 jcc 有**两条活路径**汇聚，需自定义 op 内 cache meet，风险/收益比不佳

> 来源：JIT 低成本优化 P5。本条为**已实施优化记录**：把原本非缓存感知的 field/global/nil 等 op 改为缓存感知，消除每条 op 前后对所有 promoted 寄存器的全量回写 + 失效。

---

### 详细描述

<details>
<summary><b>🔍 根因</b></summary>

`jit_emit_body` 对非缓存感知 op 在翻译前后执行 `rc_flush(j, ~0u)` + `rc_valid = 0`：把**所有** dirty promoted 寄存器回写内存并失效全部 copy。`GET_FIELD`/`SET_FIELD`/`GLOBAL_*`/`REF_*_NULL`/`UPCAST_INTF`/`NIL_CHECK` 原先都在此列。

这些 op 本身是**纯内联内存操作**（无 helper 调用、无 GC point），却被迫在每条前后全量 flush。field 密集循环里（如 `c.a = c.a + 1; s = s + c.a`），每个 field op 都回写并失效循环累加器 `s`/`i` 与对象指针 `c`，随后再重载——大量冗余内存往返。

</details>

<details>
<summary><b>📊 量化</b></summary>

release JIT，`--domtree --unroll --recursive-self-inline`，hyperfine（before = P5 前二进制，after = P5 后）：

| bench | before | after | 加速 |
|---|---:|---:|---:|
| `bench/field_loop.kl`（field 读写循环，100M 迭代） | 261.5 ms ± 6.0 | 147.4 ms ± 1.8 | **1.77×** |
| `bench/global_loop.kl`（global 读写循环，50M 迭代） | 97.0 ms ± 2.3 | 57.3 ms ± 1.8 | **1.69×** |

附带收益：`rw_loop` 热循环代码 1471→1170 B（**−20%**，field op 不再发射环绕 flush store），且循环不变对象寄存器 `r0` 被 promote 到 `rsi`——更小代码亦缓解 issue-160 的 I-cache 压力。tak/fib/ack 持平或略降（无回归）。

</details>

---

### 修复方案

<details>
<summary><b>🛠️ 已实施</b></summary>

统一范式（仿缓存感知的 `OP_MOVE` 与 `emit_div_rrr`），仅改 `src/jit/jit.c`：

- **读操作数**：对象指针 / value payload 用 `rc_load_gpr`（promoted copy 留寄存器，否则从帧加载）；value 的 tag 用 `rc_dirty_tag`（dirty copy 取 pending tag，免 flush）否则读内存。
- **写结果**（动态 tag 的 `GET_FIELD`/`GLOBAL_GET`/`UPCAST_INTF`/`NIL_CHECK` copy）：写穿 tag+payload 到帧，再 `rc_def` 使 rd 的 payload copy valid+clean（内存已当前）。bool 结果（`REF_*_NULL`）用 `rc_store(..., TAG_BOOL)` 享 WB。
- **纯 heap store**（`SET_FIELD`/`GLOBAL_SET`）：只缓存感知地读操作数，写 heap，不改任何 VM reg、无 `rc_def`。
- `rc_aware` 加入上述 op，去掉每条前后全量 flush+invalidate。
- `NIL_CHECK` 含内部 jcc，但 raise 路径经 `emit_raise_at`（`rc_flush_cold` + 跳 error）是死胡同，仅单活路径到达 copy，故安全；tag 在分支前取（one cache state per op）。

</details>

<details>
<summary><b>⏸️ 未实施（MOVE_TRUE 暂缓）</b></summary>

`OP_MOVE_TRUE`（`if rs then rd = rt`）的内部 jcc 有**两条活路径**汇聚到下一 pc：true 路径重定义 rd，false 路径 rd 不变。缓存数据流按 bytecode pc 粒度跟踪、不合并 op 内分支，直接改感知会让下一 pc 的 `rc_in` 误以为 rd 已定义。

安全做法需自定义 op 内 meet：先 `rc_mem(rd)` 回写（保住旧值），true 路径写穿 rd，op 末尾把 rd copy 失效（两路径一致），其余寄存器保持缓存感知。可行但繁琐、易错，且 `MOVE_TRUE` 在紧热循环中较少见，收益有限。故暂缓，留待后续按需实施（须补 `test_jit_regcache.kl` 的 MOVE_TRUE 场景 + CHECK_CACHE 守卫）。

</details>

<details>
<summary><b>✅ 验证</b></summary>

- `test_jit_regcache.kl` 全 7 RUN 模式（含 `KOALA_JIT_CHECK_CACHE=1` 陷阱、`KOALA_JIT=0` 解释器对照、`KOALA_JIT_THRESHOLD=1` 强制 JIT、`KOALA_JIT_WB=wt`）PASS。
- Release / Debug / ASAN 全量 lit 各 **701/701**；ctest **16/16**（含 `c_gc` 6.3 s、`c_proc_asan`）。
- `test_gc_stale_*`（6）、`test_obj*`/`test_ext_field*`/`test_intf*`/`test_global*`/`test_optional*`/`test_coalesce*`/`unwrap*` 等相关用例全过。
- 新增 bench：`bench/field_loop.kl`、`bench/global_loop.kl`（JIT 与解释器输出一致）。

</details>
