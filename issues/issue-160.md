# 160. JIT 自递归 / 直调每次调用 frame clear 的开销（issue-158 后续性能回归）

← 返回 [问题列表](issues.summary.md)

- [x] 内联清零：`emit_frame_clear` 编译期计算清零区间，消除每次调用的 C helper + `memset`
- [x] tag-only 清零变体核实：`is_ref` / `is_intf` 只读 tag（`object.h:124-127`），`TAG_NIL == 0`，只清 tag 即可（用户确认，2026-12-17）
- [x] 回归：issue-158 的 5 个 `test_gc_stale_*` 用例（默认 JIT 与 `KOALA_JIT=0`）+ Debug / Release / ASAN 全量（lit 700/700 ×3，CTest 16/16 / 16/16 / 15/15）
- [x] 性能验证：同会话 A/B 已完成（fib −15% / ack −21% / tak −13%，callgrind 证实本开销消除）
- [x] P3 残余差距归因（2026-12-17）：非编译口径问题（全优化 flags 对 tak 代码无影响）；主因是代码体积 / I-cache——130 KB 中冷路径占 ~61%（766 个重复 raise 块 ~46 KB + 255 处 frame-clear ~33 KB），cachegrind I1 缺失 7.2M（0.50%）≈29 ms（占 27%）
- [ ] P3 修复：冷路径 outlining（共享 stack-overflow / error raise stub，预估省 ~42 KB）+ 可选 imm8 / 寄存器缓存感知 move 微优化；待实施

> 来源：[issue-158](done/issue-158.md) 结案时预留的跟进项（"如后续发现调用密集场景退化，另开 issue"）。本次 JIT 低成本优化分析（Drop Bear v1 架构内）中经 callgrind 实测确认，列为 P1。

---

### 详细描述

<details>
<summary><b>🐞 现象</b></summary>

issue-158 修复（commit `d0538317`，2026-12-17）后，递归密集基准明显变慢，非递归基准不受影响：

| 基准 | DESIGN §11 Koala（修复前） | 本轮 Koala（修复后，扣 noop） | Go 本轮 | Go §11 |
|---|---:|---:|---:|---:|
| fib(40) | 288 ms | ~340 ms | 347 ms | 355 ms |
| ack(3,10) | 86 ms | ~119 ms | 190 ms | 195 ms |
| tak(32,16,8) | 73 ms | ~118 ms | 51 ms | 52 ms |
| loop-sum | 24 ms | 23.6 ms | 24.9 ms | 26 ms |
| sum | 28 ms | 27 ms | 26 ms | 27 ms |

Go 侧同机稳定，只有递归类三项退化（+18% ~ +62%）。§11 数据来自较早会话，绝对值有跨会话误差，但 callgrind 已直接证实热点（见最小复现）。

</details>

<details>
<summary><b>🧪 最小复现</b></summary>

```bash
source env.sh
./build/release/bin/koalac --write-klc -o /tmp/ack.klc bench/ack.kl
KOALA_THREADS=1 KOALA_JIT=1 valgrind --tool=callgrind --callgrind-out-file=/tmp/cg_ack.out \
    ./build/release/bin/koala /tmp/ack.klc
callgrind_annotate /tmp/cg_ack.out | head -30
```

实测（release，T=100 预编译 klc，`KOALA_THREADS=1 KOALA_JIT=1`）：

| bench | 总 Ir | `kl_frame_clear_stale` | `__memset_avx2_unaligned_erms` | 两项合计 |
|---|---:|---:|---:|---:|
| ack | 1,612,823,112 | 245,840,892（15.24%） | 212,570,835（13.18%） | **28.4%** |
| tak | 2,050,938,191 | 246,846,292（12.04%） | 404,259,184（19.71%） | **31.8%** |

即约三成指令耗在"每次 JIT 调用前的清帧 helper + memset"上。

</details>

<details>
<summary><b>🔍 根因</b></summary>

- `src/jit/jit.c:1589`（`emit_frame_clear`）在每次自递归调用（`jit.c:1621`）与 JIT→JIT 直调（`jit.c:1721`）前发射一次 C 调用 `kl_frame_clear_stale`。
- `src/runtime/eval.c:289`（`kl_frame_clear_stale`）内部 `vm_clear_grown` 走 libc `memset`。
- 清零区间在编译期完全已知，却每次都走"外部 helper 调用 + 通用 memset"：
  - 自递归（caller == callee）：`[locals + max_call_args, locals + nlocals + max_call_args)`，长度恒为 `nlocals` 个 TValue（16 B/槽）；
  - 直调：长度 `callee.nlocals + callee.max_call_args - caller.max_call_args`，≤ 0 时无需清零。
- 递归基准（fib/ack/tak 经 `--recursive-self-inline` 展开后仍有海量底层自调用）每次调用都摊到这笔固定开销；非递归基准调用次数少，无感。

issue-158 的正确性语义必须保留：**槽重新进入 GC 扫描范围前必须是 nil**；本 issue 只优化实现方式，不改语义。

</details>

---

### 修复方案

<details>
<summary><b>✅ 已实施（2026-12-17）</b></summary>

`src/jit/jit.c` 的 `emit_frame_clear`（P1，tag-only 内联清零）：

1. 编译期算出区间：`count = callee.nlocals + callee.max_call_args - caller.max_call_args`，基址 `rbx + (nlocals + caller.max_call_args) * 16`；`count <= 0` 时不发射任何指令。
2. `count <= FRAME_CLEAR_INLINE_MAX`（32）时内联：`xor rcx, rcx` + 每槽一条 `mov [rbx+disp], rcx` 只清 tag（disp8 时每条 4 字节）。只清 tag 的依据：`gc_mark_value` 仅在 `is_ref` / `is_intf` 为真时读 payload，两个宏都只读 tag（`include/runtime/object.h:124-127`），且 `TAG_NIL == 0`；用户确认该方案（2026-12-17）。
3. `rcx` 在此处是空闲 scratch（`OP_CALL` 非缓存感知，调用点缓存已写回）；`rax = ks` 保持不变，供后续建帧使用，省掉原 helper 路径末尾的 `rax` 重载。
4. 大区间（> 32 槽）保留原 helper 调用：memset 在大区间上更划算，且避免每个调用点代码膨胀。
5. **不做**"静态推断帧不含引用则跳过清零"：其他函数先前在高位栈槽留下的 stale 引用仍可能落在本区间（issue-158 场景），不安全。

</details>

<details>
<summary><b>🧭 验证（2026-12-17，release）</b></summary>

**正确性**：

- 5 个 `test_gc_stale_*` 用例（默认 JIT 与 `KOALA_JIT=0 --no-inline`）全部通过。
- `test_jit_regcache.kl` / `test_jit_osr.kl` 带 `KOALA_JIT_CHECK_CACHE=1`（含 `--domtree --unroll` 变体）通过。
- 全量回归：Release / Debug / ASAN 三套 lit 均 700/700，CTest 16/16 / 16/16 / 15/15。
- bench 输出对拍：fib `102334155`、ack `8189`、tak `9`，与修改前一致。

**性能**（hyperfine，`KOALA_THREADS=1 KOALA_JIT=1`，warmup 2 × 10 runs，同会话 A/B）：

| bench | 修改前 | 修改后 | 变化 |
|---|---:|---:|---:|
| fib | 357.5 ms | 304.5 ms | −15% |
| ack | 123.6 ms | 98.1 ms | −21% |
| tak | 121.1 ms | 105.7 ms | −13% |

callgrind 复查：`kl_frame_clear_stale` 与 `memset` 热点完全消失（JIT 代码占 97.6%）；总 Ir ack 1.61G → 1.09G（−33%）、tak 2.05G → 1.45G（−30%）。trace 确认内联形态：`xor rcx, rcx` + 每槽一条 tag store（disp8 时 4 字节）。tak 代码体积 117 KB → 130 KB（+11%，18 槽 × ~255 调用点）。

**残余差距**：tak 105.7 ms 仍高于 §11 的 73 ms（fib 304 vs 288、ack 98 vs 86 亦略高）。本 issue 的开销已被 callgrind 证实消除；§11 为跨会话基线，残余差距疑似代码体积 / I-cache 或其他提交所致，待单独归因（见常显清单剩余项）。

</details>

<details>
<summary><b>🔬 P3 残余差距归因（2026-12-17）</b></summary>

**排除编译口径**：§11（`docs/koala_co_perf.md` §11，2026-12-08 会话）用 `--domtree --unroll --recursive-self-inline` 全优化。实测带与不带这些 flags，tak 的 JIT 代码**完全相同**（1591 insns / 130351 B），故残余差距**不是 flags 差异**。当前重测 fib 301 / ack 99 / tak 107 ms（hyperfine，`KOALA_THREADS=1 KOALA_JIT=1`，bench_thr klc），与 P1 后一致。

**代码体积 / I-cache 是主因**（cachegrind，tak.klc）：

| 指标 | 值 |
|---|---:|
| I refs | 1,446,577,750 |
| I1 缺失 | 7,225,534（**0.50%**） |
| LLi 缺失 | 3,927（0.00%） |
| D1 缺失 | 147,221（0.0%，数据全在 L1D） |

I1 缺失 7.2M × ~12 cyc（L2 命中）≈ 86.7M cyc ≈ **29 ms @3GHz，占 tak 107 ms 的 ~27%**。对紧密递归核而言 0.50% 的 I1 缺失率偏高。

tak 经 recursive-self-inline 展开成 255 个调用点，单点 **422 B**，其中：

- **冷 raise 块 ~181 B/点**（VM 栈溢出 ~63 B + C 栈溢出 ~63 B + error ~55 B，三者几乎相同，仅 pc / 帧偏移 / helper 地址不同）。全函数 **766 个 raise 块 ≈ 46 KB（35%）**，极少执行却常驻代码区。
- **frame-clear ~129 B/点**（`xor rcx,rcx` + 18 条 disp32 tag store，7 B/条）。255 处 ≈ **33 KB（25%）**，每次调用都执行（热）。
- 冷路径合计 ≈ **61%**，真正热计算仅 ~51 KB。

**与 §11 的联系**：§11 在 #158 之前，无 frame-clear，tak 代码 ~97 KB；P1 内联 tag store 虽消除了 helper 调用的 Ir 开销（Ir −30%），却把代码撑到 130 KB（+33 KB），加剧 I1 压力，抵消了大部分墙钟收益（仅 −13%）。叠加既有 46 KB 重复冷 raise 块，I1 缺失 ~29 ms 解释了大部分对 §11 的残余差距。

复现：

```bash
source env.sh
KOALA_THREADS=1 KOALA_JIT=1 valgrind --tool=cachegrind --branch-sim=yes \
    --cachegrind-out-file=/tmp/p3_cg_tak.out ./build/release/bin/koala /tmp/bench_thr/klc/tak.klc
KOALA_THREADS=1 KOALA_JIT_TRACE=1 ./build/release/bin/koala /tmp/bench_thr/klc/tak.klc 2>tak.trace
```

</details>

<details>
<summary><b>🛠️ P3 修复方案（待实施）</b></summary>

1. **冷路径 outlining（主修复，纯收益）**：把每个调用点内联的 3 个 raise 块（VM 栈溢出 / C 栈溢出 / error）改为 `jmp` 到函数级共享 stub（冷区集中放置）。各点仅在分支前把差异量（pc、帧基址偏移）置入寄存器，stub 复用同一段 raise 代码。预估 766 块 × ~55 B → 255×3×5 B jmp + 少量 stub，**省 ~42 KB**，代码 130 → ~88 KB。冷块极少执行，outlining 不增加热路径开销（仅多一次 jmp），语义不变。
2. **frame-clear 体积**：disp32 tag store（7 B/条）可考虑用基址寄存器偏移缩短，但 frame-clear 是热路径，不宜 outlining（会退回 helper 调用开销）；保持 P1 内联。
3. **可选微优化**：寄存器缓存感知 move（当前 `move` 即便值已在寄存器仍从 `[rbx+..]` 重载再写回，16 B/4 insn；属 P5 范畴）；imm8 / `test reg,reg` peephole。
4. 验证：`test_gc_stale_*` 5 例 + 三套全量回归；tak/fib/ack 同会话 A/B + cachegrind I1 缺失复查；bench 输出对拍（tak 9 / fib 102334155 / ack 8189）。

属较大 JIT 改动（GC 敏感），按小步骤实施，先 outlining 再测。

</details>