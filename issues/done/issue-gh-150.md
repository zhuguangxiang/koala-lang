# gh-150. CMS GC 栈扫描认领 stale-epoch 竞态致 SIGSEGV（kl_g_claim_frozen CAS 后未复检 gc_epoch）

← 返回 [问题索引](../issues.summary.md)

- [x] 定位根因：gdb 条件 catchpoint 捕获真实致命 fault（GC 线程 gc_mark_stack 阴影栈循环，si_addr=0xb/0x13，ss->count 垃圾）
- [x] 实证：ks->gc_epoch == snap_epoch 且 gc_scanning==1、state==KS_DONE、shadow==NULL（GC 认领了已覆盖/已完成的 G）
- [x] 修复：kl_g_claim_frozen CAS 成功后复检 gc_epoch，已当前则释放认领跳过（镜像切入通道双重检查）
- [x] 回归：「CAS+复检」提取为 kl_g_claim_try 内联助手（vm.h），co_p.c 在 epoch 预检/stack_base 过滤后调用，语义不变；确定性白盒 test_claim_stale_epoch 10 断言（真实切入通道编排竞态窗口），负向对照成立（去掉复检恰 2 断言红）
- [x] 验证：修复后高并发复现 0/1600（修复前 2/1200）+ 全量门槛全绿（三套 lit 737/0/1、C 18/18·18/18·17/17、cms 白盒 debug/asan 181·release 168、压力基线 0/480+随机 0/240、cms≡stw 6/6 SAME）

---

### 详细描述

<details>
<summary>🐞 现象</summary>

CMS 并发 GC 压力测试（`test/stress/gc_cms_stress.sh` 5.2 随机相位）低频捕获 debug SIGSEGV：

- 配置 `KOALA_GC_MODE=cms KOALA_GC_MAX=933K KOALA_GC_PERCENT=129 KOALA_THREADS=3`，负载 `test/test-run/test_gc_cms_pressure.kl`。
- 崩溃率约 0.2%–0.5%（并行复现 2/1200；gdb ptrace 扰动下更易暴露）。
- 崩溃栈：GC 线程 `gc_mark_stack` (gc_cms.c:833) `gc_mark(*(Object**)ss->slots[i])`，`si_addr` 为小整数（0xb/0x13），`ss->count` 为垃圾值（如 4160272896）。
- 由 gh-146 步骤 5.2 压力脚本补强（随机 KOALA_GC 参数 + 输出 sentinel 校验）暴露；非 5.1b 快照位图 / 5.2 脚本改动引入，属存量 cms 栈扫描竞态。

</details>

<details>
<summary>🔍 根因</summary>

栈扫描认领协议（设计 §5）的 stale-epoch 竞态：

- `kl_g_claim_frozen` (co_p.c) 在 `sched.lock` 内**先查 `gc_epoch` 落后、再 CAS `gc_scanning` 0→1** 认领 G。
- 切入通道 `gc_stack_scan_switch_in` (gc_cms.c) **不持 `sched.lock`** 更新 `gc_epoch`/`gc_scanning`。
- 窗口：GC 查到 epoch 落后后、CAS 前，切入通道可能已 CAS 认领→shade→置 epoch=本周期→释放 scanning→**恢复该 G**。GC 的 CAS 随后成功（scanning 已归 0），认领了一个 epoch 已当前、已恢复甚至已完成的 G。
- GC 遂并发扫描正被改写/已回收的栈：ShadowStack 节点位于 G 的 C 栈区，G 完成经 `release_exec` 回收复用后，GC 持有的 `ss` 悬空，`ss->count`/`ss->slots[i]` 为垃圾 → SIGSEGV。
- 对照：`gc_stack_scan_switch_in` 在 CAS 成功后**已复检** `gc_epoch`（gc_cms.c:923），claim 通道缺这一步，二者不对称。

</details>

<details>
<summary>🧪 最小复现</summary>

```bash
source env.sh
export LD_LIBRARY_PATH="$PWD/build/debug/lib:$LD_LIBRARY_PATH"
export KOALA_GC_MODE=cms KOALA_GC_MAX=933K KOALA_GC_PERCENT=129 KOALA_THREADS=3
# 时序竞态，需并行/重复跑（单次未必触发）
for i in $(seq 1 300); do
  build/debug/bin/koala test/test-run/test_gc_cms_pressure.kl >/dev/null 2>&1 || echo "crash $i"
done
```

gdb 定位：条件 catchpoint `catch signal SIGSEGV` + `condition 1 (unsigned long)$_siginfo._sifields._sigfault.si_addr != (unsigned long)&kl_poll_page`（过滤正常 safepoint fault），崩溃时打印 `ss`/`i`/`ss->count`/`ks->gc_epoch`/`ks->gc_scanning`/`ks->task.state`。

</details>

---

### 修复方案

<details>
<summary>🛠 修复</summary>

`kl_g_claim_frozen` (src/runtime/co/co_p.c) CAS 成功后复检 `gc_epoch`：若已等于 `snap_epoch`（切入通道已覆盖），释放认领（`gc_scanning=0`）并跳过。持 `gc_scanning` 期间切入通道 CAS 失败而等待，epoch 不会再变，复检稳定。镜像切入通道的双重检查。

正确性：epoch 落后 ⇒ 未被切入/STW-1/spawn 覆盖 ⇒ G 冻结（运行 G 必经切入或 STW-1 置 epoch）；GC 持 scanning 且 epoch 落后时切入通道阻塞，G 保持冻结，扫描安全。

可测性重构（语义不变）：「CAS + 复检 + stale 释放」提取为 `kl_g_claim_try` 内联助手（include/runtime/vm.h，KoalaState 定义处），`kl_g_claim_frozen` 循环保留 epoch 预检/stack_base 过滤后调用。助手可被白盒测试直接驱动，确定性编排竞态窗口（单体函数内部无法从外部插入交错）。

</details>

<details>
<summary>✅ 验证</summary>

- 修复后高并发复现（4 worker × 400，同崩溃配置）**0/1600**（修复前 2/1200）。
- 全量门槛全绿：`./test-debug.sh` / `./test-release.sh` / `./test-asan.sh` 三套 lit 737 pass/0 fail/1 unsupported、C 套件 18/18·18/18·17/17；压力三 profile ×40 基线 0/480 + 随机 0/240 = 0/720；cms≡stw 6/6 SAME。
- 确定性白盒回归 `test_claim_stale_epoch`（test/test-c/test_gc_cms.c，10 断言）：① epoch 落后未认领→认领成功持 scanning；② gc_stack_scan_done 发布→epoch 置位、scanning 归 0；③ 已持认领→第二认领者 CAS 失败且标志不动；④ **竞态窗口**：重置 epoch 落后，真实 `gc_stack_scan_switch_in` 覆盖并发布，随后 `kl_g_claim_try` CAS 胜出→必须复检放弃、scanning 归 0。负向对照：临时去掉复检，恰 ④ 的 2 断言红（rc=1），恢复后全绿。cms 白盒 debug/asan **181/181**（+10）、release **168/168**（+10，断言不依赖 NDEBUG）；三套全绿 lit 737/0/1、C 18/18·18/18·17/17。设计升 v4.13（§5 助手描述 + §11.2 回归行）。

</details>