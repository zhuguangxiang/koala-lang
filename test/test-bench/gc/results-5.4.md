# gh-146 5.4 开放项测量回填（§14 第 3/5/8 项）

date: 2026-12-23, host: Linux 7.0.0-48-generic
bin: build/debug/bin/koala（M2/M3/M5）、build/release/bin/koala（M1/M4）
原始日志: /tmp/gc54/（易失；关键数值以本文件与设计 §11.2.2 为准）

方法（零生产/测试代码改动）：
- M1: `nm build/release/lib/libkoala.so | grep -cE 'gc_verify|gc_snap'` = **0**（release 编译期剔除复核）。
- M2: debug cms pause 负载（snap off）stats 基线，env 同 run_gc_bench.sh（MAX=64M/percent=100/THREADS=1）。
- M3: `valgrind --tool=callgrind` 跑 debug cms a1 live10000（21 周期、fallback 全 0），
  `callgrind_annotate --inclusive=yes` 取 gc_verify_marked inclusive Ir 占比；
  native debug 同负载 wall 0.16s 作 Ir→ms 校准。
- M4: callgrind 跑 release stw jit1 max256M gc_throughput.kl ++ --test；
  kl_jit_set_field inclusive Ir / 调用次数（cfn 边 calls= 求和，16,800,016 =
  write_loop 14M + Cell.__init__ 2.8M）= 单写 helper 路径指令成本。
- M5: gdb 下启动 debug koala，`tbreak gc_cms_collect` 首周期入口
  `set var gc.snap_enabled=1` 后 continue（snap map 每周期懒 init/fini，故安全）；
  与 M2 snap-off 对照 stw1。gdb batch rc=1 为其退出码，非负载失败
  （sentinel 齐全、周期数与 off 一致：9/23/10）。
- S1: 解析 5.3 原始 stats（/tmp/gc_bench_53c）与 M2 debug stats 的 scan(CO_MARK) 峰值。

## 项 3：release VERIFY 策略（决策维持 v4.10）+ debug 参考成本

| 量 | 值 |
|---|---|
| release nm gc_verify/gc_snap 符号 | 0 |
| callgrind 全程序 Ir（debug cms live10K，21 周期） | 2,053,688,427 |
| gc_verify_marked inclusive Ir | 76,060,242（**3.70%**） |
| native debug wall（同负载） | 0.16 s → VERIFY ≈5.9 ms/全程 ≈**0.28 ms/周期** |
| debug stw2 mean/max（live10K，含 VERIFY） | 0.846 / 1.398 ms（VERIFY 约占 1/3） |
| debug stw2 mean/max（live100K） | 4.634 / 7.474 ms（随活堆增长，O(全 span)） |

结论：VERIFY 成本集中于 Remark(stw2)，仅 debug/asan 参考；release 零成本（编译期剔除）。

## 项 5：JIT helper 成本（stw 默认模式 SET_FIELD 额外 helper 调用）

| 量 | 值 |
|---|---|
| callgrind 全程序 Ir（release stw jit1 256M） | 1,898,270,061 |
| kl_jit_set_field inclusive Ir | 352,800,336（18.59%） |
| kl_jit_set_field 调用次数 | 16,800,016 |
| 单写 helper 路径成本 | **21.0 Ir/写**（含内联 no-op 屏障 store） |
| field_write 实测（stw jit1 256M） | 3.919 ms / 2e6 写 = **1.96 ns/写** |
| field_write 实测（stw jit0 256M） | 10.380 ms / 2e6 写 = 5.19 ns/写（JIT+helper 快 2.6×） |
| cms−stw 差（jit1，活跃屏障增量） | 256M: 4.015−3.919=0.096 ms（+2.4%）；8M: 4.101−4.072=0.029 ms（+0.7%） |

结论：stw 下 field_write 单写成本主体即 helper 调用壳 + no-op 屏障检查（≈21 Ir/写，
循环开销仅数 Ir）；cms 活跃 SATB 屏障仅 +0.7–2.4%。内联开关检查 / stw 直存快路径
可回收 helper 壳大部分成本，列后续优化（不入步骤 5）。

## 项 8：S1 等待上限 + 快照位图 debug STW-1 量级

S1 上限实现值 `GC_S1_WAIT_MS 50.0`（gc_cms.c，B3）。实测 CO_MARK(scan) 峰值：

| 来源 | scan 峰值 |
|---|---|
| release 5.3 全矩阵（a2 gs4000） | 4.609 ms |
| debug a2 gs4000 | 7.638 ms |
| debug a1 live100K | 5.516 ms |
| debug a2 gs1000 | 2.554 ms |

距 50ms 上限 ≥6.5× 余量，矩阵内从未触顶；滞后栈由 Remark 吸收，上限仅极端饥饿兜底 → 维持 50ms。

snap-on（M5）vs snap-off（M2）debug stw1/stw2（ms，mean/max）：

| 负载 | stw1 off | stw1 on | stw2 off | stw2 on |
|---|---|---|---|---|
| a1 live100K | 0.130 / 0.594 | 0.498 / 1.999 | 4.634 / 7.474 | 4.408 / 4.866 |
| a2 gs1000 | 0.092 / 0.184 | 0.416 / 3.368 | 2.129 / 4.095 | 2.386 / 2.981 |
| a2 gs4000 | 0.286 / 0.657 | 0.768 / 2.382 | 14.243 / 27.059 | 14.912 / 27.169 |

结论：snap 建位图使 debug STW-1 均值 +0.3–0.5ms（0.42–0.77ms）、峰值 2.0–3.4ms，
量级 10⁻¹ms 均值 / 10⁰ms 峰值（debug -O0 口径）；stw2 无显著变化（审计成本淹没于
VERIFY 噪声）。不入生产基准（B2），opt-in 至步骤 6（决策 B 维持）。