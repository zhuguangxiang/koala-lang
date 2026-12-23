# gh-146. CMS 并发 GC v4.6 实施总跟踪：SATB + 惰性栈 + 并发清扫

← 返回 [问题索引](../issues.summary.md)

- [x] 拍板：KOALA_GC_MODE（确认）/ hashset 遍历顺序不处理 / 不拆分用 #146 / CMake 注释 gc.c 改编 gc_cms.c（超集，运行时选 stw/cms）
- [x] 步骤 0 前置：gc.mode + 原子六态、颜色访问宏、gc_ready/gc_fini_fast（公开，含 quiesce）、只读审计、GC_FULL 周期规则、cms 双阈值 minor/major
- [x] 步骤 1 WBCache（原 WBBuffer）：P-local buffer + filled 队列 + 空闲池 + force_full 骨架 + 故障注入 + 单测（Processor.wb 挂载随步骤 2）
- [x] 步骤 2 屏障原语 + class + list：gc_wb_* + seqlock + gc_wb_values_store/move（2.1✅）+ class JIT helper（2.2✅）+ list 全写点（2.3✅）；其他容器移步骤 6
- [x] 步骤 3 状态机：A1 扫完置黑（3.1✅）+ STW-1/CO_MARK/Remark（3.2/3.5✅）+ gc_epoch 双通道（3.3✅）+ 双读 tag（3.4✅）+ 交错测试 A1/A2/C2（3.6✅，C1 dict 延步骤 6）；清扫暂 STW（并发 CO_SWEEP 留步骤 4）
- [x] 触发模型重构（2026-12-22）：删 percent / trigger→minor_trigger / major 改 max 压力阀（**固定 80%，不可配**，KOALA_GC_MAJOR 已删）+ 防抖动 + OOM 门等待回退修复 + 冗余合并（wb_value_obj/root_list）+ 62 断言 + 512K 压力 lit
- [x] 步骤 3 缺陷 B1/B1-R：CO_MARK 灰扫 ks 读已释放元数据 + 已结束 G result 漏标（A″ 已修复：stable/volatile 拆分 + finish seqlock 发布，白盒 74/74、asan 压力 12/12）
- [x] 步骤 3 缺陷 B3：周期末 mcache 断言位于世界恢复后（已移入停稳区；debug 回归×3 + release + asan 全绿，压力 12/12）
- [x] 步骤 4 清扫回退（review 完成，设计 v4.7）：4.0 设计修订✅ + 4.1 基础设施✅（epoch 参数/大对象盖戳/原子计数/free 拆段）+ 4.2 GC 线程取走式并发扫✅ + 4.3 sweep-on-take+G2✅ + 4.4✅ 大对象并发清扫（gc.lock 批量游标摘链+锁外 free，判定/释放共享件；附既有断言多加载 straddle 误报修复）+ 4.5✅ 回退/gc.collect/G4 复核+白盒（fallback/G4 覆盖，cms 129/129；压力门槛脚本 ×40 三 profile 0 失败）
- [x] 步骤 0–4 全量 review 修订（2026-12-22，设计升 v4.9）：R-A seqlock 写侧 fence + 扫描侧 payload relaxed 读 / R-B ticket done_freed 快照 / R-C 小对象清扫一次性摘链 / R-D trigger relaxed 原子 + kick 窗口文档化；栈扫描自旋 pause、过期注释、cms 范围约束入 gc.h（cms 143/143，三套全绿，压力三 profile ×40=0/480，cms≡stw 一致）
- [x] 步骤 5 验证基准（2026-12-22 修订为 5.0–5.4，cms 负载限 class+list；2026-12-23 全部完成）：
  - [x] 5.0 统计基础设施（2026-12-22）：GCCycleStats 加 stw1_ms/stw2_ms/fallback 原因，GCStats 加累计停顿与 pressure_fallbacks/buffer_fallbacks，std/gc get_stats + KOALA_GC_DEBUG=stats 暴露；白盒 test_stats_pauses_fallbacks 15 断言（cms 158/158），三套全绿、压力三 profile ×40=0/480、cms≡stw 一致
  - [x] 5.1a VERIFY（debug/asan 编译期强制 `#ifndef NDEBUG`，release 完全编译剔除，无运行时开关）：E3 三断言（过滤 perm/age/BYTES/NOSCAN、Remark 末与回退后无灰、黑对象子引用非白），全堆局部检查等价「可达⇒黑」；白盒 +7（含 3 fork 死亡测试）cms debug/asan 165、release 158
  - [x] 5.1b 快照位图（2026-12-22，设计升 v4.11；debug/asan 编译期、release 剔除；opt-in `snap_enabled` 至步骤 6，决策 B）：E1 扫全部 G 栈、HashMap 指针集作旁路位图+独立遍历栈、不改颜色不占 gray_dq；STW-1 建位图 / Remark 末审计「快照可达⇒已标记」/ 回退只丢弃不审计；白盒 +6（含 fork 故障注入死亡测试）cms debug/asan 171、release 158
  - [x] 5.2 压力脚本补强（2026-12-22）：双相位（确定性基线 512K/{4,1}P/percent100 保 0/480 可比 + 种子化随机 KOALA_GC_PERCENT 50–200/MAX 512K–2M/THREADS 1–4，第 3 参 seed 默认 146 可复现，逐次 manifest 留档）+ 每次运行校验退出码与输出 sentinel（pressure「stress ok」/task_meta「task meta ok」，负向对照成立）；VERIFY 编译期自动生效（release 无）。随机相位暴露存量栈扫描竞态 → 另开 gh-150 已修复（kl_g_claim_frozen CAS 后复检 gc_epoch）；门槛三 profile ×40 基线 0/480+随机 0/240=0/720。gh-150 后续✅ 确定性白盒回归：「CAS+复检」提取为 kl_g_claim_try 内联助手（vm.h，co_p.c 调用语义不变），test_claim_stale_epoch 10 断言编排真实切入通道覆盖→GC CAS 胜出→复检放弃（负向对照成立：去掉复检恰 2 断言红）；cms debug/asan 181·release 168，三套全绿（lit 737/0/1、C 18/18·18/18·17/17），设计升 v4.13，gh-150 归档关单
  - [x] 5.3 基准（2026-12-23）：release + 关位图（B2）矩阵 26 运行全过，停顿 vs 堆大小/挂起 G 曲线对照 stw（并发 régime cms 0.03–0.08ms 较 stw 低 25–50× 且基本持平，验收 D-1 成立；压力 régime 回退主导）、回退率（小堆 100%）、吞吐 cms≈stw + JIT helper field_write 快约 2.5×；数据留档 results-5.3.md + 设计 §11.2.1。期间修复 cms 退出挂起 gh-151（gc_quiesce 前置排空，设计升 v4.14）
  - [x] 5.4 回填 §14 第 3/5/8 项（2026-12-23，设计升 v4.15，留档 results-5.4.md + §11.2.2；第 2/7 项移步骤 6）：项 3 release nm 0 符号复核 + callgrind debug VERIFY 参考成本 3.70% 全程序指令（≈0.28ms/周期 @10K live）；项 5 callgrind stw helper 21.0 Ir/写 ≈1.96ns/写（field_write 单写主体），cms 活跃屏障仅 +0.7–2.4%、jit0 对照 5.19ns/写；项 8 S1 上限 50ms 维持（scan 峰值 release 4.609/debug 7.638ms，≥6.5× 余量）+ gdb 零改动开 snap 测 debug STW-1 均值 +0.3–0.5ms/峰值 2–3.4ms。步骤 5（5.0–5.4）全部完成
- [x] 步骤 6 其他容器与写点（机制完成后）：dict/hashset/collections/linkedlist/其余写点 + R6 复核（6.1–6.5 全部完成，容器缺口已闭合）；**放开全类型 cms 验收属独立决策，在明确拍板前仍关闭**（与 `gc.snap_enabled` 默认值翻转一并裁定；2026-12-23 拆出 [gh-152](../issue-gh-152.md) 独立跟踪，暂不解决）
  - [x] 6.1 dict entries GC 块化 + 屏障（2026-12-23，设计升 v4.16，留档 test/test-bench/gc/results-6.1.md）：`DictEntries` + `dict_entries_type` 按 capacity 整块扫（C1/M3）、`owner` + `entries_blk` 经 `dictmap_publish_entries` → `gc_wb_store_ptr` 发布（旧块 shade 后本轮不 free）、set/del/resize/clear/fini 全写点接屏障、hash/fmt/foreach 回调前复制 + `kl_gc_protect*`、四处 init 传 owner；回归 lit `test_gc_cms_dict_satb.kl`（cms/stw × {4,1}P @512K，含类键 hash 回调风暴 + update 合并）+ 压力脚本第三负载；三套 gate lit 739/0/1 + C 18/18·18/18·17/17、压力三 profile ×40 基线 0/720 + 随机 0/360 = **0/1080**、cms≡stw 哨兵一致；§14 第 2 项计数口径实测回填（entries 块 72 + 40·cap 字节计入堆、indices 仍 malloc 不计；2000 dict × 24 entry +2004 块 / +≈2.6MB）。期间一次孤立 SIGABRT 定位为**负载超堆配额的真 OOM**（cms/stw 皆现、无 VERIFY/断言失败），非屏障缺陷：负载改为「48 worker × 24 entry + 每 8 次主 dict 操作 gc.collect()」后 P=32 并行 192 次 0 失败
  - [x] 6.5 其余写点 + R6 复核（2026-12-23，设计升 v4.17，留档 test/test-bench/gc/results-6.5.md）：审计暴露**存量追踪缺口**——`gc_scan`/`gc_expand` 只调 `tp->_mark`、不按 `_nfields` 兜底，`instance_mark` 仅由 `kl_new_type` 挂载，故 `kl_reg_type` 注册的静态 native 类型字段在 **stw/cms 两模式皆漏标**（最小复现：`re.compile` 后 churn+`gc.collect()` 读 groupindex → `dictobj.c:80` 断言 rc=134，默认 stw 即现）；按用户拍板 **B 方案**给 7 个静态类型补显式 `_mark`（re.Pattern、zlib.Decompress、binary.BinReader、socket 四地址类型），**不**加 `_nfields` 兜底扫描；发布后覆写写点接 `gc_wb_store`（zlib `_publish`/`_set_tail`、re `_pattern_init`，先构造新值再屏障存储）；R6「channel 缓冲/timer 堆」本仓不存在记 N/A，根/perm 写点由「STW-1 快照旧值 + §3.2 新值定理」确认无需屏障（A3 措辞更正）；新增回归 `test_gc_native_fields.kl`（5 用例 × 3 RUN：default/cms@512K·4P/stw@512K·4P），三套 gate lit **741/0/1** + C 18/18·18/18·17/17、koala 库自测 **118/118**（29 包）。release 首跑一次 `test-ir/test_escape.kl` FAIL 定位为**外部进程在 lit 运行窗口内改写该未跟踪文件**的竞态（mtime 19:50:44 落在跑内），重跑 741/0/1、安装版与新版 `--dump=escape` 输出逐字相同，非本轮缺陷
  - [x] 6.3 collections（Stack/Deque/Queue）元素存储 GC 块化 + 屏障（2026-12-23，设计升 v4.18，留档 test/test-bench/gc/results-6.3.md）：Stack `Vector` → `TValue *array + capacity + size`；Deque/Queue `Ring` → 新增 TValue 专用 `GcRing`（`collections/gcring.h`，header-only、带 `owner` 供判色；**common/ring.h、vector.h 未动**，sqlite3 等外部消费者不受影响）；扩容/flatten 发布新块走 `gc_wb_store_ptr`、槽写走 `gc_wb_values_store`、移位走 `gc_wb_values_move`，pop 靠整块容量扫描**免 shade**，clear 经屏障丢块，`_free` 删除、`_mark` = `gc_mark(array)`，fmt/`__eq__` 回调前复制 TValue；wrap 态 flatten 改**换新块**以避开 malloc 临时缓冲（新块生而为黑 ⇒ 拷贝免屏障）；回归 lit `test_gc_cms_collections.kl`（cms/stw × {4,1}P @512K）+ 压力脚本第四负载；§14 第 7 项计数口径实测回填（**528 B/容器** = 16 槽头 + cap32×16，三者一致；空容器零存储）
  - [x] 6.4 linkedlist 节点 GC 对象化 + 屏障（2026-12-23，设计升 v4.18，留档 test/test-bench/gc/results-6.4.md）：节点 malloc/free → GC 对象 `ll_node_type`（`_mark` 标 value + next），**去 sentinel 改 NULL 终止双向链**；`ll_link_back/front/before` 改链走 `gc_wb_store_ptr`，`ll_unlink` **先显式 `gc_wb_shade` value 再改链、绝不 free**（C4 细化：不依赖节点颜色与是否重扫），`__setitem__` 走 `gc_wb_store(node,…)`，clear 丢 first/last（shade 首节点即传递保留全链），迭代器 `_mark` 补 `gc_mark(cur)`（正/反向共用，cur 可能指向脱链节点）；回归 lit `test_gc_cms_linkedlist.kl`（4 RUN，含迭代器跨 collect 存活 + `__eq__` 回调风暴）+ 压力第五负载；计数口径 **64 B/节点**（16 + 48），**每元素一个 GC 块**，24 元素/表 ⇒ 1536 B，为连续存储容器的 **2.9 倍**（2000 表 ×24：normal 2033→50033、used 360.0KB→3.3MB）。6.3+6.4 合计：三套 gate lit **743/0/1** + C 18/18·18/18·17/17、koala 库自测 **118/118**、稳定性复跑 **60 次 0 失败**、压力 `all 40`（5 负载）三 profile 各基线 0/400 + 随机 0/200 = **0/1800**、cms≡stw 哨兵一致。期间修掉**存量退出窗口缺陷**：`koala_finalize` 把 `kl_fini_static_types()` 排在 `gc_quiesce()` 之前，在途 CO_MARK 读已释放类型元数据 → asan heap-use-after-free（`test_gc_cms_exit_inflight.kl` 全套 lit 争用下 2/2 必现，单跑 0/30、24 路并行 0/288）；按 `origin/cms` 分支顺序把 `gc_quiesce()` 前置到函数首行修正，三套 gate 随之全绿（该负载不加载 collections，与容器改动无关）
  - [x] 6.2 hashset 改用 dictmap + 全部 API 改造（2026-12-23，设计升 v4.20，留档 test/test-bench/gc/results-6.2.md）：`HashSetObject.map` 由链式 `HashMap` 改 `DictMap`，set 即「value 槽恒 `no_value` 的 map」（nil tag 整块扫描天然跳过，只追踪 key），删 `HashSetEntry` 与每元素 malloc/free；**`dictmap.c` 未改一行**——屏障 6.1 已接好，换底即继承；`common/hashmap.*` 未动（symtbl/parser 仍在用）。全部 API 改造：add=`dictmap_set` 的 inserted、remove=`dictmap_del`、`__contains__`=`dictmap_get`、len/empty=`dictmap_count`、clear=fini+init、`_mark`=`gc_mark(entries_blk)`、`_free`=`dictmap_fini`、迭代器 `DictMapIter`；7 个集合代数（update/|/&/-/sym_diff/is_subset/is_superset）保留三分支控制流、body 收敛到 `_hashset_put/_has/_del/_copy_all`，hashset 快路径复用源 `e->hash`，取自他人 entries 的 key 先复制 + `kl_gc_protect_value` 再进回调（§10.2）；equal 签名 `void*`→`TValue*` 语义逐字保留。`hashset.c` 925→795 行、malloc/free 归零。**遍历顺序悬置项实证消解**：旧 `HashMap` 本就带 `ord_list` 保插入序，「100 元素乱序插入+删 1/3+重插 50」新旧遍历序列**逐字一致**⇒**无可观测行为变化**，`hashset.kl` doc 由「unspecified」改插入序属**文档纠正**。**真实前后对比**（安装版 19:59 恰为改造前实现，6.3/6.4 当时拿不到）：2000 集合×24 normal **2039→4039**（1 块/集合→2 块/集合）、used **373.1KB→3.1MB**（+≈2.74MB）；每集合新增计堆 ≈1456 B（entries cap32 请求 1352 B + 尺寸类圆整 + 对象增长 ≈32 B）；空集合零 entries；3 轮 churn 后**精确回到基线**、checksum 648000 两侧一致。E2 触发次数（回归负载 @512K）：**cms 12/13、stw 12/13 逐轮一致**，cms 1P 1 次回退、stw fallback 恒 0。新增回归 lit `test_gc_cms_hashset.kl`（4 RUN，覆盖全部 API × hashset/seq/iter 三种源 + 类元素 hash 回调风暴）；三套 gate lit **744/0/1** + C 18/18·18/18·17/17、0 份 ASan 报告，既有 `test_ut_hashset.kl`（1797 行）与 dict 侧 4 个回归全过。两次自误均非产品缺陷：2000 集合 @512K 四配置同点 OOM（6.1 已载明口径陷阱）、`which koala` 指安装版致手动复跑打到旧码（gate 自身用本地构建故计数有效）。**压力脚本扩至 6 负载**（第六负载即该回归，sentinel「hashset satb ok」+ 确定性 `sum:` 行）：`all 40`（seed=146）三 profile 各基线 **0/480** + 随机 **0/240** = **0/2160**、fail 文件 0、三 manifest 各 40 条 hashset 记录确认入跑；**cms≡stw 哨兵校验**：四配置（cms/stw × {4,1}P @512K）输出**逐字一致**（sum=13555980），diff 两两全等
- [x] gc.c 退役（2026-12-23，用户拍板「4 测试换 gc_cms.c 底座 + 桩 + 钉 stw + 删除 gc.c」，设计升 v4.21）：`src/runtime/gc.c`（1147 行）删除，`gc_cms.c` 成为唯一 GC 实现。依据：gc.c 早已不参与 libkoala 编译，仅剩 4 个 C 白盒测试（test_gc/test_gc_shadowstack/test_proc/test_proc_asan）直接编译它，测试只用 `gc.h` 公开 API + 调度器桩；nm 对比 gc_cms.c 符号为超集，no-op 桩在 stw 模式惰性。改动：4 测试 CMake 换 gc_cms.c + 追加 gcwb.c；test_gc/shstk 各补 `kl_g_claim_frozen` 链接桩（返回 0）；ctest 钉 `KOALA_GC_MODE=stw`（test_gc 三条 stw 语义断言在 cms 下本就不成立，非缺陷；cms 语义由 test_gc_cms 188 断言覆盖）。**测试逻辑零改动**：/tmp 试装 test_gc 43/43（debug ×6 + release）、shstk 9/9、proc 36/36、proc_asan 36/36；三套 gate lit **744/0/1** + C **18/18·18/18·17/17**、0 份 ASan 报告、0 编译告警
- [x] 决策 B 拆出独立跟踪（2026-12-23 拍板「独立 issue 跟踪，暂时不解决」）：放开 §11.2 全类型 cms 验收 + 翻转 `gc.snap_enabled` 默认值 → [gh-152](../issue-gh-152.md)；本单全部功能（步骤 0–6 + gc.c 退役）完成，随之归档关单

---

### 详细描述

<details>
<summary>🎯 目标</summary>

按 `docs/koala_gc_cms.md` v4.6（§0–§16，六轮 review 完毕，无已知正确性缺陷）实施 CMS 并发标记清除 GC：SATB 删除屏障 + 惰性栈 + 并发清扫。工作分支 `cms_v4`（用户手动创建）。默认 `stw` 路径行为不变（容器存储改造除外，见步骤 2）。本 issue 为总跟踪，步骤级子 issue 实施时按需另开。

</details>

<details>
<summary>🧭 执行规则与关键约束</summary>

- 每小步：说明修改意图与受影响文件 → 用户确认 → 修改 → `./build-debug.sh` + `./test-debug.sh` + `./test-release.sh` + `./test-asan.sh`（nohup 后台 + 轮询日志）。
- 无问题回复「no problem，all pass」；有问题立即停止，按规范记录现象/最小复现/建议测试到 `issues/`，等用户指示。
- Git 只读；提交、分支操作由用户手动执行。
- 代码规范：禁三目运算符；多行注释 `/*` 与 `*/` 各占一行、中间行 `*` 对齐；代码分段落。
- **两类改动区分（E2）**：屏障/状态机仅 cms 生效、stw 零改动；容器存储改造（2.3–2.6）两模式都生效，是有意的行为变化，须过三套回归并单独测量触发次数/内存/hashset 性能。

</details>

<details>
<summary>✅ 已拍板（2026-12-21）</summary>

1. **开关名**：`KOALA_GC_MODE=stw|cms`（确认，与 `KOALA_GC_MAX`/`KOALA_GC_PERCENT` 前缀一致）。
2. **hashset 遍历顺序不处理**（2026-12-21 原裁定，**2026-12-23 已被 6.2 取代**）：原将 6.2 开放寻址改造排除、cms 屏障接入因 GC_BYTES 存储一并暂缓。用户后续明确指令「改造 hashset，用 dictmap 改造，同时完成全部 api 的改造」，6.2 已落地；实测旧 `HashMap` 的 `ord_list` 本就保插入序，故**无遍历顺序行为变化**，原顾虑自然消解（详见 6.2 条与 results-6.2.md）。
3. **不拆子 issue**：全部用 #146 跟踪。
4. **文件组织**：CMake 注释原 `runtime/gc.c`，改编 `runtime/gc_cms.c`（gc.c 整份副本 + CMS，超集）；`KOALA_GC_MODE` 在 gc_cms.c 内运行时选 stw/cms，默认 stw。`gc.h` 不动；屏障放恒编译的 gcwb.c（stw 退化普通写）。原 gc.c 留作参照不编译。
5. **生命周期 API 精简**：公开 `gc_init`/`gc_ready`/`gc_fini`/`gc_fini_fast`；原 `gc_stop` 更名公开 `gc_fini_fast`（fast-exit 收尾：停 GC 线程 + safepoint_fini，堆留 OS；`gc_quiesce` 的断言空闲 + 永久关门并入）；`gc_fini` 调 `gc_fini_fast` 后遍历释放堆。fast-exit 判定留 vm.c（`kl_fast_exit_enabled` 改 static、不暴露），正常退出调 gc_fini、fast-exit 调 gc_fini_fast。gc.h 移除 gc_stop、新增 gc_ready/gc_fini_fast（第 4 条「gc.h 不动」据此调整）。详见设计 §9.3。
6. **cms 触发模型（2026-12-22 修订，取代 12-21 双增长阈值）**：删 `percent` 字段与 `KOALA_GC_MINOR`；增长系数统一 `KOALA_GC_PERCENT`→`minor_percent`（stw/cms 共用，stw 公式不变），`trigger` 更名 `minor_trigger`。minor = GOGC 式并发周期触发 `clamp(live×(1+p/100), min_trigger, major_base)`；major = GOMEMLIMIT 式 full GC 压力阀，**阀固定在 max 的 80%（`GC_MAJOR_PERCENT`，不可配；`major_percent` 字段与 `KOALA_GC_MAJOR` 已删，删 major<minor panic）**，`major_base = max − max(max×20/100, min_trigger)`（headroom≥max 取 max）；防抖动 `live+headroom/2>base` 时阀推迟到 max。超 max 门改为等待一次回收回退后才 panic。详见设计 §9 与进展段。

</details>

<details>
<summary>🔎 源码核对（本轮 review）</summary>

- 现有环境变量 `KOALA_GC_MAX`/`KOALA_GC_PERCENT`（gc.c），新开关推荐 `KOALA_GC_MODE`。
- hashset 实际在 `src/objects/hashset.c`（非 collections native），步骤 2 文件清单已按此更正。
- 调度器在 `src/runtime/co/`（co_g.c/co_p.c/co_m.c/co_stack.c），与 §12 一致。

</details>

<details>
<summary>📌 进展</summary>

- **0.1 完成（2026-12-21）**：`cp gc.c gc_cms.c`（整份副本）；`GCMode` 枚举 + `GCHeap.mode` + `gc_init` 解析 `KOALA_GC_MODE`（默认 stw，非法 panic）；`src/CMakeLists.txt` 注释 `runtime/gc.c`、加入 `runtime/gc_cms.c`。**六态原子化**：`GCState` 扩为 DONE/FULL/MARK_ROOTS/CO_MARK/REMARK/CO_SWEEP，`gc.state` 改 `_Atomic`（release 写/acquire 读，`GC_STATE_GET/SET` 宏）；stw 的 `_do_collect` 改为 `GC_FULL` 下直跑 mark_roots/scan/sweep（去掉原 MARK_ROOTS→MARK→SWEEP 状态循环），仅用 DONE/FULL。
- **0.2 完成**：`GC_COLOR_GET/SET` 宏（relaxed 字节原子，x86/aarch64 与普通 mov 生成代码一致）；全部 16 处 `hdr->color` 改走宏。cms 的 acquire/release 留步骤 3。
- **0.3 完成**：公开 API `gc_init`/`gc_ready`/`gc_fini`/`gc_fini_fast`；原 `gc_stop`→公开 `gc_fini_fast`（幂等 stopped 守卫 + 永久关 gate + quit/join + 断言 GC_DONE + safepoint_fini，quiesce 并入，堆留 OS）；`gc_fini` 调 `gc_fini_fast` 后 flush + 遍历释放堆；vm.c 正常退出调 `gc_fini`、fast-exit 调 `gc_fini_fast`（`kl_fast_exit_enabled` 改 static 不暴露），`kl_m_start` 后调 `gc_ready` 开 gate；gc.h 移除 gc_stop/新增 gc_ready/gc_fini_fast。**cms 双阈值**：`KOALA_GC_MINOR`/`KOALA_GC_MAJOR`（percent 增长，默认 100/200，严格 strtoull 校验，major<minor panic），仅存储，步骤 3/4 接入触发。
- **0.5 完成**：`GCHeap.cycle` 每周期 ++（FULL 含，置 sweep 前，对齐 cms Remark→CO_SWEEP）；`GCSpan.sweep_epoch` uint32_t；`sweep_epoch` 移入 `GCLarge`（仅大对象用，加 32 位 reserved，GCLarge 32→48B），`GCHeader` 恢复 uint64_t reserved（16B 头不变）；`gc_sweep` 置存活 span/large sweep_epoch=cycle。相等比较 + 每周期重盖章故 32 位回绕安全；sweep-on-take 留步骤 4。
- **0.4 完成**：只读审计结论见下「🔎 步骤 0.4 审计」。
- **1.1–1.3 完成（2026-12-21）**：命名 **WBCache**（对仗 MCache，原 WBBuffer）。新增 `gcwb.h`/`gcwb.c`：`WBCache`=256 指针+n+List link；全局 filled 队列+free_pool+pthread 锁（**禁嵌套**：锁内仅链表摘挂，malloc/free 锁外，fini 先摘链后锁外 free）；`gc_wb_push/flush`（取 `WBCache**`，P-无关可单测）+`take_filled/return`+计数；`force_full` 原子单调（release/acquire，置 gcwb.c，gc.c 消费留步骤 3/4）+`gc_wb_set_fault` 故障注入；耗尽置 force_full、保留旧缓冲与记录、不覆盖。`src/CMakeLists.txt` 恒编 gcwb.c；`test_gcwb.c` 27 断言（提交/还池/复用/耗尽/单调）。**Processor.wb 挂载与屏障接入留步骤 2**，stw 零调用。验证：debug/release lit 735/0 失败 C 17/17、asan lit 735/0 失败 C 16/16；冒烟 cms/stw 一致。
- **2.1 完成（2026-12-21）**：屏障原语落 `gc_cms.c`（声明 `gc.h`），命名 **`gc_wb_*`**（API 不暴露 SATB）：`gc_wb_store/_store_ptr/_shade/_shade_ptr` + `gc_wb_values_store`（inline 转发）/`gc_wb_values_move`。非 CO_MARK 一次 acquire load 退化普通写；CO_MARK 下查**扫描单元**颜色（acquire，A2/C3）未黑才 shade 旧值（只记录不改色，过滤 NULL/type/perm），seqlock 三步写（nil 哨兵 release→payload→tag release，§8.1）；store_ptr 查逻辑宿主 owner 色 shade 旧存储块 + release 发布；move 仅目标区间 shade 后 memmove。记录走 **per-P `Processor.wb`**（co.h 加字段紧邻 MCache，对齐 cms 分支）：gc_cms.c 的 `gc_wb_record` = `gc_wb_push(&kl_p_current()->wb, obj)`，懒分配、`gc_fini` 按 P 释放；gcwb.c 保持 P-无关（移除 thread-local 替身 `wb_cur` 与 `gc_wb_thread_fini`）；`gc_wb_init/fini` 挂 gc_init/gc_fini。**顺序决定：屏障（步骤 2）先于状态机（步骤 3）**——无屏障时 CO_MARK 并发删除会漏标，故先接屏障再并发。新增 `test_gc_cms.c`（**白盒 include gc_cms.c** 驱动 gc_switch/颜色，零生产测试钩子、旧用例零改动；轻量 co stub 仿 test_gc.c）20 断言全过。验证：debug/release lit 735/1/0 C 18/18、asan lit 735/1/0 C 17/17；冒烟 cms/stw 一致（屏障休眠）。2.3 待做。
- **2.2 完成（2026-12-21）**：class 字段写屏障接线（参考 cms 分支 step 5，适配 v4 三参 `gc_wb_store(blk,slot,val)`）。解释器 `vm_ops.h` OP_SET_FIELD 与 JIT 统一走 `gc_wb_store(inst_obj, &fields[off], val)`（实例=扫描单元 blk）；新增 helper `kl_jit_set_field`（eval.c，声明 jit.h），`emit_set_field` 改 `emit_call_abs` 并**删原内联 store**（禁重复写），`rc_aware()` 移除 OP_SET_FIELD→非 aware，翻译循环调用前 `rc_flush(~0u)`、调用后失效缓存。**M4 只读审计**：JIT 内联堆对象字段写仅 `emit_set_field`；`emit_global_set` 写 perm 根全局（§3.5 快照着色豁免）；其余 RAX 基 store 为 KoalaState 元数据（非 GC 对象）；native 无 `fields[]` 直写绕过点（typeobj.c/libs 无需改）；帧清理 `emit_frame_clear`（jit.c:1692）已覆盖 callee 变更（issue 158）。新增记录级单测 `test_instance_field_store`（真实 InstObject 布局、off>0、白实例 shade 旧引用/黑实例跳过，3 断言）。验证：debug/release lit 735/1/0 C 18/18、asan lit 735/1/0 C 17/17（c_gc_cms 含新用例全过）。
- **2.3 完成（2026-12-21）**：list 全写点接入（参考 cms 分支 step 5，适配 v4 原语）。**写点全在 `listobj.c`**（22 处屏障调用；解释器/JIT 经 native 方法，无外部直写绕过点）。映射：**P 换 array**（expand_capacity/clear）`gc_wb_store_ptr(list,&list->array,new)` 查宿主色 shade 旧块；**S 单槽**（append/prepend/setitem/extend×3/set_slice×5/insert/reverse 交换）`gc_wb_values_store(list->array,slot,val)`；**M 搬移**（prepend/extend×2/set_slice×2/insert/pop 中/remove/delete/sort 回写）`gc_wb_values_move(list->array,dst,src,n)`；**D 纯删除** delete 移除区间先 `gc_wb_shade(list->array,base+start,end-start)` 再搬移（防 move 目标区间短于移除区间漏 shade）。**关键语义**：① 扫描单元=array VALUES 块而非 ListObject（A2/C3：黑 ListObject+白 array 仍须 shade）；② 容量内 append 走 S 即覆盖 C2 共享视图别名；③ move 用普通 memmove，撕裂读由步骤 3 读侧双读兜底（写侧只 shade）；④ pop 头/尾仅移 start/end，值仍在整块容量扫描内+返回为根，免屏障；⑤ 新建初始化（_list_init/from_array/_add/list_slice/kl_new_list 填新黑块）§3.5 豁免。移除两处 `// write_barrier` 占位注释。新增记录级单测 `test_list_append_scan_unit`（黑 ListObject+白 array 仍 shade、黑 array 跳过）+`test_list_array_replace`（白宿主 shade 旧 array/黑宿主跳过），c_gc_cms 共 29 断言全过。验证：debug/release lit 735/1/0 C 18/18、asan lit 735/1/0 C 17/17；list 冒烟（append/setitem/insert/pop/remove/delete/reverse/sort/extend/slice 赋值/getslice/add/iadd/clear/嵌套 list）解释器+JIT（threshold=1，compiled 13）cms/stw 输出逐字一致。
- **遗留三问核结（2026-12-21）**：① `gcwb.c` `nr_filled`/`nr_free` 注释互换→已对调修正（纯注释：`nr_filled` 计 filled 队列、`nr_free` 计 free_pool，与 push/take/return 增减一致）；② `gc_fini_fast` 不释放 per-P `wb` 属正确——fast-exit 本意堆+malloc 全留 OS，`gc_fini` 才按 P `free`（与 cms 分支 `gc_stop`/`gc_fini` 一致），无需改；③ 懒分配+`force_full` 即 v4.6 设计（§3.4：池与 malloc 均失败置 `force_full`、保留旧 buffer 及记录、走全量 STW 回退），cms v1 的 `gc_ready` 预分配+panic 已被 `force_full` 协议取代，无需改；`force_full` 消费留步骤 3/4。
- 验证：debug/release/asan 三套全绿（lit 735/1 unsupported/0 失败；C debug·release 16/16、asan 15/15）；冒烟 cms→3、stw→3、bad mode→panic、major<minor→panic、bad minor→panic。stw 行为不变。
- **注意**：C 单元测试（test_gc/test_gc_shadowstack/test_proc 等）在 test/test-c/CMakeLists.txt 里**直接编 `src/runtime/gc.c`**，测的是原 stw；后续 cms 的 C 测试（步骤 1.3/5）须改为编 `gc_cms.c` 或新增 cms 专用目标。
- **3.1–3.6 完成（2026-12-21）cms 首次真正并发**：
  - **3.1 A1**：`gc_scan` 拆 `gc_scan_body`+`gc_scan_one`；cms 扫描期间保持灰、`_mark`/values 遍历完成后 release 置黑（mutator acquire 读黑即保证扫描已结束）；stw 保持先黑后扫零改动。
  - **3.4 双读**：`gc_mark_value` CO_MARK 下双读 tag（acquire）+payload+acquire fence+tag2，nil 哨兵/变 tag 跳过（写侧屏障已 shade 旧值、新值快照可达或黑新，跳过安全）；intf 用 tag1 作 itab 指针（稳定类型元）；stw 普通读。
  - **3.3 惰性栈双通道**：`KoalaState` 加 `_Atomic gc_epoch/gc_scanning`；`gc.snap_epoch=cycle+1`（STW-1 置，Remark cycle++ 后相等）。认领协议：`kl_g_claim_frozen`（co_p.c，**sched.lock 内** CAS gc_scanning 0→1 认领滞后 epoch 的冻结栈，与 finish()/release_exec 闭合竞态）→ GC 线程锁外 `gc_stack_scan_claimed`（gc_mark_stack 入灰队+置 epoch release）；切入通道 `gc_stack_scan_switch_in`（co_p.c schedule 切入前，shade 栈根入本 P buffer，mutator 不得推 GC 灰队）；`release_exec` 先 `gc_stack_wait_scan` 等认领释放再回收栈区；`kl_g_mark` CO_MARK 不直接扫栈（栈统一走双通道）；spawn `gc_g_spawn_epoch`（CO_MARK 置 snap，栈空由黑 TaskObject 覆盖）。STW-1 `gc_mark_g_root_cms` 仅扫运行中 ks（ts->current==ks）置 epoch。
  - **3.2/3.5 状态机**：`gc_cms_collect`（GC 线程，cms 恒启用含单 P 走 ticket）编排 STW-1（stop/wait→MARK_ROOTS→flush→snap_epoch→`gc_mark_roots_cms`→**发布 CO_MARK 先于恢复**）→ CO_MARK（`gc_co_mark` 消费 filled+展开灰队+`kl_g_claim_frozen` 扫冻结栈，终止=灰队空&filled 空&无滞后冻结栈 S1，或 force_full，或 50ms 等待上限 B3）→ STW-2（stop/wait→REMARK→flush→查 force_full/超 max）。`gc_remark` 收齐 filled+各 P partial（原地消费 reset）→标记扫描增量→排空灰队→扫漏网 ks→cycle++→force_full reset。回退 `gc_cms_fallback_full`（丢弃记录/灰队→`gc_reset_colors` 普通块置白 perm/root 不动→GC_FULL 全量 mark+scan+cycle+++sweep）。**分配 §4**：CO_MARK 分配黑（小/大，perm age255 永不黑 A3，慢路径后读 state）；`gc_cms_alloc_gate`（运行周期不重启 trigger，minor 从 DONE 启周期，超 max 置 force_full，gate_open 启动窗口保护）；`gc_alloc_block` assert 放宽 DONE/CO_MARK/CO_SWEEP。**清扫暂 STW**（Remark 停稳内 gc_sweep→DONE；并发 CO_SWEEP/sweep-on-take 留步骤 4）。`gc_post_collect` 提取公共收尾（cms minor/major 双阈值重算）。`gc_thread_main`/`gc_collect` 按 mode 分派（stw 单 P 内联，cms 恒 ticket）。
  - **3.6 交错单测**：`test_gc_cms.c` 新增 5 用例 14 断言（A1 扫后置黑序+黑单元免 shade、A1 灰中途 shade、C2 切片别名容量内 append 黑宿主白 array、CO_MARK 排空灰队、Remark 消费 partial+cycle++），共 43 断言。A2 由 2.3 `test_list_append_scan_unit` 覆盖；**C1（dict resize/entries）延步骤 6**。旧 gc.c（test_gc/test_proc 编）补 CMS 栈通道 no-op（stw 参照永不并发）；test_gc_cms.c 补 `kl_g_claim_frozen` stub。
  - **验证**：debug/release lit 735/1 unsupported/0 失败、C 18/18（c_gc_cms 43 断言）；asan 待回。冒烟 list（interp+JIT threshold=1+4P）与压力（200 G 并发 list 变更+主线程共享 list+周期 gc.collect，4P 512K 堆，interp+JIT）cms/stw 输出逐字一致（sum=95769750）；cms 200K 分配跑 81 周期（与 stw 同）。stw 行为不变。
- **触发模型重构 + 缺陷修复完成（2026-12-22，取代 12-21 双增长阈值）**：
  - **字段收敛**：删 `percent`（与 `minor_percent` 真冗余），`trigger`→`minor_trigger`；`minor_percent` 统一读 `KOALA_GC_PERCENT`（删 `KOALA_GC_MINOR`，stw/cms 共用，stw 公式不变），注释明确 minor = 并发周期触发（GOGC 式增长）。
  - **major 改压力阀（GOMEMLIMIT 式）**：阀固定在 max 的 80%（`GC_MAJOR_PERCENT`，不可配；实施时曾误做成 `KOALA_GC_MAJOR` 可配 + 钳 50..95，2026-12-22 订正删除，见下）；`gc_major_headroom = max(max×20/100, min_trigger)`、`gc_major_base = max − headroom`（headroom≥max 取 max，硬上限接管）；`gc_init` **无条件**初始化 `major_trigger`（修此前恒 0）。`minor_trigger = clamp(live×(1+minor_percent/100), min_trigger, major_base)`（stw 上限仍 max）。防抖动：回收后 `live + headroom/2 > major_base` → 阀推迟到 max + warn（每次迁移一条），live 回落恢复 base。
  - **门控接线**：`gc_cms_alloc_gate` `used ≥ major_trigger` → `gc_wb_force_full()`（Remark 回退 full STW，替代 Go mark assist/pacing，koala 明确不做）；**OOM 门修复**——超 max 且 gate_open 即 `gc_collect()` 等待回退（去掉 `state==DONE` 限制，ticket 路径同时等运行中周期结束），回退后仍超才 panic。修 512K+4P 压力间歇 OOM panic。
  - **冗余合并**：`gc_mark_value` stw 分支复用 `wb_value_obj`；root_list 遍历提取 `gc_mark_root_list`（stw/cms STW-1 共用）。栈遍历保留 `gc_mark_stack`/`gc_stack_shade_roots` 双份（mark vs shade 动作不同，热路径不加间接调用，评估后不合并）。
  - **测试**：test_gc_cms.c 新增 6 用例 19 断言（阀四档表、minor≤base、防抖动推迟/恢复、门 force_full+incoming 计入、stw 不变、env 钳制），共 62 断言；新增 lit `test_gc_cms_pressure.kl`（512K、4P/1P、timeout 60）。实施中捕获并修复 2 处自身缺陷：① gc_init 仅 cms 分支初始化 major_trigger（白盒 init 后切 mode 时门恒置 force_full）→ 改无条件；② 新测试期望值未计 live/100 整除截断（差 60B）→ 改同公式计算。
  - **验证**：debug 62/62、test_gcwb 27/27；压力冒烟 4P×5 + 1P 全 `stress ok`；三套回归全绿（lit 737 发现/736 过/1 unsupported/0 失败，C debug·release 18/18、asan 17/17）；cms≡stw 512K 4P 输出逐字一致（sum=95769750）。
  - **asan 压力复现发现步骤 3 缺陷 B1（见下「🐞 步骤 3 缺陷 B1」）**：4P 512K 间歇 SEGV（6 次中 2 次），触发模型修复本身有效（debug/release 压力全过、无 OOM panic）。
- **B1/B1-R/B3 修复完成（2026-12-22）**：
  - **B1（A′→A″）**：STW-1 经 `gc_g_mark_meta` 标全部存活 G 的 fn/args；CO_MARK 灰扫不读 volatile 元数据与栈（release_exec 并发 free args 的 UAF 消除）。
  - **B1-R（A′ 回归，A″ 修正）**：已结束 G 移出 sched.all 后 result 仅经 Task 灰扫可达，A′ 全跳过导致后续周期漏标（对象结果 lit 确定性崩、gdb 证实 sweep 0xDB 毒化）。A″ 拆 `gc_g_mark_stable`（result/group 恒标）+ `gc_g_mark_meta`（fn/args 停稳专用）；`finish` 经新增 `gc_wb_store_one` seqlock 发布 result（拍板保留）。review 确认 group 全库无写点、ks 无复用池。
  - **B3**：`gc_cms_collect` 周期末 mcache 断言从 stw `_do_collect` 照搬时落到 `gc_start_world` 之后，与 mutator 首次分配的 `gc_refill` 竞态（lit 22 并发偶发）；移入停稳区（sweep 后、GC_DONE 前），纯位置移动。
  - **测试**：白盒新增 `test_g_meta_stw1`/`test_g_meta_co_mark_skip`（poison fn/args + result/group 真值断言）/`test_g_result_finished`（已结束 ks 灰扫标 result + store_one 两态），共 **74/74**；新增 lit `test_gc_cms_task_meta.kl`（对象参数+对象结果，512K 4P/1P）。
  - **验证**：debug 回归**连跑 3 轮**全绿（lit 738 发现/737 过/1 unsupported/0 失败，C 18/18）；release 同全绿 C 18/18；asan lit 737/0 C 17/17；**asan 新旧压力脚本各 6 次全过**（B1 SEGV、B1-R 断言、B3 断言均消失）；lit cms 4P×3/1P/stw 4P 输出一致（sum=57837600）。
- **clang 可移植性修复（2026-12-22）**：`GC_STATE_GET/SET` 原用 `__atomic_load_n/store_n` 访问 `_Atomic GCState state`，clang 的 `__atomic` 内建拒绝任何 `_Atomic` 限定地址（报 "address argument to atomic operation must be a pointer to integer or pointer"，GCC 接受）。改用 C11 `atomic_load_explicit/store_explicit`（与 active/nstopped、wsdeque 惯例一致；`__atomic` 内建仅用于非 `_Atomic` 字段如 hdr->color、slot->tag）。clang 21 `-fsyntax-only` gc_cms.c 与白盒均过，gcc 三套回归全绿。
- **订正：major 阀不可配（2026-12-22，用户指出实施偏离拍板）**：触发模型重构时拍板为「阀固定 max 的 80%、不开放配置」，实施误做成 `major_percent` 字段 + `KOALA_GC_MAJOR` 环境变量（钳 50..95），文档/issue 记录随之走样。订正：删字段与环境变量解析，`GC_MAJOR_DEFAULT/MIN/MAX` 合并为固定常量 `GC_MAJOR_PERCENT 80`，headroom 直接用常量；白盒 `test_env_major_clamp` 改 `test_valve_fixed_ratio`（残留 env 被忽略、阀恒 80%，断言数不变 74）；设计 §9 与本 issue 相关表述同步订正。防抖动与 major_trigger 计算逻辑不变。
- **步骤 4 review 完成（2026-12-22，4.0，设计升 v4.7）**：对照 §7 与 gcspan.c/gc_cms.c 现有代码，发现 3 个按原文实施必错的正确性缺陷并修订设计：**R1** 原「GC 线程留链持锁扫、放锁后 free」自相矛盾——放锁窗口 mutator 可经 `gc_span_get` 取走该 span 开始分配，与 GC 的 freelist 归还竞争 `freelist/nfree`；改为**取走式清扫**（锁内摘链→独占扫+free→持锁归类归还），所有权不变式覆盖 GC 线程，无需放锁后从链表头重走。**R2** `gc_sweep` 收尾 `CNT_SET(used_size/nr_normal)` 整体覆写 + `gc_post_collect` 的 `gc.count=0` 会抹掉 CO_SWEEP 期 mutator 的原子增量（used 偏小、触发/OOM 门失准）；改逐块原子增减，count/nr_normal 清零移 Remark 停稳区，stats.last 清扫统计字段原子累加（sweep-on-take 使 mutator 参与）。**R3** `gc_alloc_block` 大对象 calloc 后 `sweep_epoch` 恒 0、从未盖戳，§7.3「先查 epoch 再查颜色」会把 CO_SWEEP 期新生白大对象误杀；分配时置 `lg->sweep_epoch = gc.cycle`。另补 G1–G8：`gc_span_get` 加 epoch 参数（empty span 取走盖戳，gcspan.c 不读全局 cycle）、`_free` 违约分配重入 `gc_refill` 的 cur[] 覆写泄漏防护、`gc_span_reclass` 并发版锁序 central→heap、CO_SWEEP 期 force_full 保留到下轮 Remark（压力信号）、B3 断言随迁 Remark 末、full 链仅 GC 扫的完成性论证、on_free 线程上下文注释、ticket 等待延长（G8）。子步重划 4.0–4.5（4.1 只改基础设施不改并发行为，隔离 R2/R3 风险）。
- **4.1 完成（2026-12-22，基础设施，行为不变）**：① `gc_span_get` 加 `uint32_t epoch` 参数（gcspan.h/c），empty span 取出时盖戳、partial 复用保留原戳（sweep-on-take 前提）；gc_refill 传 `gc.cycle`，旧 gc.c 传 0（无 cycle 概念），test_gc_span.c 10 处调用更新 + 新增 `test_epoch_stamp` 2 断言（empty 盖戳/partial 保留），27/27。② `gc_alloc_block` 分配即置 `lg->sweep_epoch = gc.cycle`（R3：calloc 的 0 非有效戳）。③ 计数逐块原子化（R2）：新增 `CNT_SUB` 宏；`gc_sweep_span`/大对象循环 WHITE free 即 `CNT_SUB(used_size)`、存活/old `CNT_ADD(nr_normal,1)`；删 `gc_sweep` 收尾两处 `CNT_SET` 覆写；`gc.count`/`nr_normal` 清零从 `gc_post_collect` 移入三处停稳区（`gc_remark` cycle++ 后、`gc_cms_fallback_full`、stw `_do_collect`）。④ `gc_free` 拆三路径（S3 准备）：`gc_free_small`（span 独占/停稳，无锁）、`gc_large_unlink`（gc.lock/停稳）、`gc_large_release`（已摘链，无锁，perm 记账留此）；`gc_free` 保留为 fini 用 wrapper。**验证**：构建零 error/warning；白盒 span 27/27、cms 74/74、gcwb 27/27、gc 43/43、shadowstack 9/9；三套回归全绿（debug/release lit 737/0/1 + C 18/18，asan lit 737/0/1 + C 17/17）；**asan 压力 18/18**（旧 cms_stress3×6 + pressure×6 + task_meta×6）；cms≡stw 512K 4P 输出逐字一致（sum=95769750）；release 冒烟 stress ok/task meta ok；clang `-fsyntax-only` gc_cms.c+gcspan.c 过。附带发现既有词法 bug（`1+1` 无空格解析失败）→ 另立 **gh-148**，与本步骤无关。
- **4.2 完成（2026-12-22，GC 线程取走式并发扫）**：① `gc_cms.c` 新增 `gc_co_sweep`（§7.1 R1）：逐 size class 持 central 锁摘落后戳 span（owner=-2，GC 独占）→ 锁外独占 `gc_sweep_span`（钩子/freelist 归还/原子计数全在锁外，S3）→ 持锁按 nfree 归类归还（进 empty 再持 heap 锁，G3 锁序 central→heap）；每 8 个 span `sched_yield` 让路；CO_SWEEP 期 force_full 保留到下轮 Remark（G4），quit 不中止清扫（`gc_fini_fast` join 后要求 DONE，周期必须收尾）。② `gc_sweep` 拆 `gc_sweep_small`+`gc_sweep_large`，STW wrapper 保留给 stw 模式与 full 回退；大对象清扫暂留 Remark 停稳区（4.4 并发化）。③ `gc_cms_collect` 正常路径重构：Remark+大对象扫后 **B3 断言移 Remark 末**（停稳区、恢复世界前）→ 发布 CO_SWEEP 恢复世界 → `gc_co_sweep` → 收尾 `gc_post_collect`（retune/release_empty/stats，mutator 运行中）→ DONE，无第三次 STW；回退分支早返回（B3+DONE+恢复世界）。④ `gc_span_get` 临时安全闸（gcspan.c）：partial 只取 `sweep_epoch == epoch` 的 span，落后戳留给 GC 清扫器——mutator 不会向清扫器可能访问的 span 分配（非 CO_SWEEP 期 central 戳全等于当前周期，过滤为 no-op）；4.3 换 sweep-on-take。gcspan.h owner 注释补 -2。⑤ 测试：`test_epoch_stamp` 改测临时过滤（落后不复用/empty 盖戳/同周期复用，2→4 断言，span **29/29**）；白盒新增 `test_co_sweep_takeaway`（8 断言：白垃圾 freed/黑翻白+age/盖戳归还/partial 归类/used 扣减/nr_normal/stats）+ `test_co_sweep_full_list`（5 断言：full 链也扫 G6/全翻白/full 归类/计数/不重扫），cms **87/87**。**验证**：gcc `-fsyntax-only` 过；三套回归全绿（debug/release lit 737/0 失败/1 unsupported + C 18/18，asan lit 737/0/1 + C 17/17）；debug+asan 压力各 **18/18**（cms_stress3×6 + pressure×6 + task_meta×6，asan detect_leaks=1）；cms≡stw 三 profile 输出逐字一致（sum=95769750）。
- **4.3 完成（2026-12-22，sweep-on-take + G2）**：① `gc_span_get` 移除 4.2 临时同周期过滤：锁内摘第一个 partial as-is（落后戳也取走，owner=P），gcspan.c 保持无 GC 颜色/钩子知识的 G1 分层；empty 盖戳不变。② `gc_refill` sweep-on-take（§7.1）：取走后 `sweep_epoch != gc.cycle` 即在 P 独占期（所有锁外）调 `gc_sweep_span` 整 span 清扫（钩子/freelist 归还/原子计数全锁外，S3），盖戳安装 cur[sc]；仅 CO_SWEEP 会发出落后戳（cycle 在 Remark 递增，CO_MARK 期 central 戳全等于当前周期，不会误扫）。③ **G2 重入防护**：违约钩子在扫期间重入 gc_refill 安装内层 cur[sc] 时外层不覆写——已扫已盖戳的外层 span 经 gc_span_put 归还 central，使用内层 span（无泄漏）；debug 用 `_Thread_local` 钩子深度计数（FREE_HOOK_ENTER/LEAVE 包住 _free/on_free 四处调用点）+ gc_alloc_block 入口 ASSERT；契约写入 gc.h（on_free 线程上下文：GC 线程/sweep-on-take mutator/收集线程）。④ R2 配套：`gc_sweep_span` 的 stats.last 六个清扫字段改 CNT_ADD（mutator 与 GC 线程并发累加；大对象循环仍 STW，4.4 并发化）。⑤ 测试：`test_epoch_stamp` 改测 take-as-is（落后取走/戳保留/同周期复用，span **29/29**）；新增 `test_sweep_on_take`（9 断言：落后取走不跳过/cur+owner/垃圾 freed/黑翻白+age/盖戳/used 扣减+nr_normal/stats/新白对象落已扫 span/再取不重扫）+ `test_sweep_on_take_g2`（4 断言：钩子触发/内层 cur 不被覆写/外层 span 归还不泄漏/外层先扫后还；钩子经内部 gc_alloc_small 分配模拟 release 态违约重入，避开 debug 入口断言），cms **100/100**。**验证**：三构建零告警；clang `-fsyntax-only` 过；三套回归全绿（debug/release lit 737/0 失败/1 unsupported + C 18/18，asan lit 737/0/1 + C 17/17）；debug+asan 压力各 **18/18**（cms_stress3×6 + pressure×6 + task_meta×6，asan detect_leaks=1）；cms≡stw 三 profile 输出逐字一致（sum=95769750）；白盒 gcwb 27/27、gc 43/43。设计 §7.1 mutator 段对齐实现拆分（v4.8：锁内 as-is 摘链 + 锁外独占扫、G2 归还 central 细节）。
- **4.4 完成（2026-12-22，大对象并发清扫）**：① 抽判定/释放共享件：**`gc_large_sweep_one`**（先 epoch 后颜色——`sweep_epoch==cycle` 的新生/已扫块永不 free 永不翻；old（age≥threshold）保留并 CNT_ADD；WHITE 返回 1 待摘；BLACK 翻白 + age++ + 盖戳 + CNT_ADD alive）与 **`gc_large_sweep_free`**（on_free 钩子 + stats + `gc_large_release` + `CNT_SUB(used_size)`，全锁外 S3）。② `gc_sweep_large`（stw 模式与 cms full 回退，世界停稳无锁走链）改用共享件，stats 全部 CNT_ADD（R2）。③ 新增 **`gc_co_sweep_large`**（§7.3）：游标分批推进，每批持 `gc.lock` 至多摘 `GC_LARGE_BATCH=8` 个垃圾/查 `GC_LARGE_SCAN=64` 个节点入本地 garbage 链 → 放锁批量 free → `sched_yield`；**游标跨放锁窗口恒有效**（mutator 只 append 不 free GC 块、且抢同一把 gc.lock，新生带本周期戳 R3），一趟头→尾终止、无块重扫；在 `gc_co_sweep` 末尾调用。④ 删 `gc_cms_collect` Remark 处 `gc_sweep_large()` 与「step 4.2 interim」注释（大扫不再停稳）。⑤ 顺手修既有宏卫生 bug：`#define GC_LARGE(hdr)` 参数名与 `offsetof(GCLarge, hdr)` 成员名冲突 → 参数改 `h`（gc.c 版本用 `sizeof(List)` 无冲突，未动）。⑥ 白盒新增 `test_co_sweep_large`（混合判定 + on_free 钩子 + 新生白大对象不误杀 + 二趟不重扫）与 `test_co_sweep_large_batch`（20 垃圾 + 3 存活跨批游标），cms **112/112**（+12）。**附既有缺陷修复**：asan 压力间歇 abort 定位为 `gc_alloc_block` 入口断言对状态做三次独立加载、跨过合法 `CO_SWEEP→DONE` 并发翻转而误报（非停稳竞态、非 4.4 逻辑回归），改单次快照断言（见下「🐞 步骤 4 缺陷 B4」）。**验证**：三构建零告警；白盒 cms 112/span 29/gcwb 27/gc 43/shadowstack 9；三套回归全绿（debug/release lit 737/0 失败/1 unsupported + C 18/18，asan lit 737/0/1 + C 17/17）；debug+asan 压力各 **18/18**；**asan cms_stress3 ×200 = 0 失败**（修复前 ~5/100）；cms≡stw 三 profile 输出逐字一致（sum=95769750）。设计 §7.3 补游标/批量协议与共享件说明、WHITE 行改「锁内摘链 + 锁外 gc_large_sweep_free」、v4.8 版本行补 4.4。
- **4.5 完成（2026-12-22，回退/gc.collect/G4 复核 + 白盒 + 压力门槛）**：① 只读语义复核：**§9.1 回退协议成立**（丢 filled/partial/灰队 → `gc_reset_colors` 复位白（perm/root 不动）→ force_full 复位 → GC_FULL 完整重标重扫 → 统一收尾）；**§9.2 gc.collect ticket 成立**（等当前周期收尾 + 追加一轮）；**G4 成立**（force_full 仅在 Remark 末与 fallback 复位，均先于 CO_SWEEP；`gc_post_collect`/DONE 不复位 → CO_SWEEP 期置位保留至下轮 Remark）。② 白盒补 fallback/G4 覆盖空白：新增 `test_fallback_full`（13 断言：pending 记录丢弃/partial 清空/灰队丢弃/force_full 复位/cycle++/perm root 经 _mark 保全 survivor+child/无根垃圾与屏障宿主释放/计数停稳区清零后重计/stats）与 `test_g4_force_full_persists`（4 断言：Remark 清位/CO_SWEEP 置位/post_collect+DONE 后保留/下轮 Remark 可见），cms **129/129**（+17）。③ 配套加固：`gc_cms_fallback_full` 入口 debug 断言 cur[] 全空（前置条件显式化：调用方 STW-2 必须先 flush，否则 cur[] span 对 reset/sweep 不可见）；修 `gc_cms_collect` 头注释过期句（大扫已并发）。④ 压力门槛落地：`test/stress/gc_cms_stress.sh [profile=debug|release|asan|all] [repeats]`（asan 下限自动抬 40；pressure/task_meta × {4P,1P} × repeats；cms/512K/timeout 120/detect_leaks=1/KOALA_GC_VERIFY=1 前瞻设置，5.1 前 no-op）。**发现（非正确性，已拍板不另立 issue）**：M6「gc.collect 等待不占住 M」现实现为 cond_wait 阻塞整个 M（简化实现，语义正确但占住 M），保留现状。**插曲**：首版 test_fallback_full 6 断言失败——测试漏 `gc_flush_mcaches()`（生产 STW-2 先 flush 再 fallback；cur[] span 不在 central 链，reset/sweep 均扫不到），补 flush + 入口断言后全过，反向验证生产前置条件成立。**验证**：三构建零告警；白盒 cms 129/span 29/gcwb 27/gc 43/shadowstack 9；三套回归全绿（debug/release lit 737/0 失败/1 unsupported + C 18/18，asan lit 737/0/1 + C 17/17）；**压力门槛 debug/release/asan 各 ×40 = 0/160 失败**（脚本）；cms≡stw 三 profile 输出逐字一致（sum=95769750）。
- **§9.2 异步触发优化 A（2026-12-22，M6 复核衍生，不另立 issue）**：复核 M6 时发现更严重的同源问题——cms **minor 触发也走同步 ticket 等待**（`gc_cms_alloc_gate` 旧调 `gc_collect()`），分配碰到 minor 阈值的 mutator 会阻塞到整个周期结束（含 STW-1/CO_MARK/Remark/CO_SWEEP），违反 §9.2「trigger 触发的周期异步」，单 P 时 cms 退化为近似 STW（GC 只是换线程执行）。**修复 A**：新增 `gc_cms_kick()`（持 `gc.lock`，仅 `done==requests` 无待服务请求时 `++requests`+signal GC 线程，立即返回不等待），gate minor 触发改调它；**over-max OOM 门与显式 `gc.collect` 保持同步 ticket**（须观察回收后的堆）。背压不变（major 阀 force_full + over-max 等待兜底）。白盒新增 `test_cms_kick_async`（5 断言：低于阈值不登记/阈值异步登记一次且 done 不动/待服务不重复/非 DONE 不 kick/服务后再登记；白盒无 GC 线程，若同步等待会挂死，用例跑通即证异步），cms **134/134**。**验证**：三套回归全绿（debug/release lit 737/0/1 + C 18/18，asan lit 737/0/1 + C 17/17）；压力门槛三 profile ×40=0/160；cms≡stw 三 profile 一致（sum=95769750）；周期数 cms=11 vs stw=10（512K/4P，无 OOM/回退爆炸）。**B（显式 gc.collect 挂起 G、不占住 M）分析**：可行——`unpark` 无 P 安全（走 `global_runq_put`）、`kl_g_park` 仅 RUNNING G 生效（非 G/无 G 须回退 cond_wait）、用独立 `collect_mu`+原子 done 镜像可避开队列锁嵌套（GC 线程释放 gc.lock 后再 unpark）；但 A 已解决主要矛盾（热路径 minor 触发），B 仅惠及显式 gc.collect 高频场景，改动与测试成本中等，**已拍板暂缓（2026-12-22）**，可行性分析与重启条件独立跟踪于 [gh-149](../issue-gh-149.md)。**补充只读核实**：M:P 静态 1:1 绑定（co_m.c）无 handoffp/P 交接机制，cond_wait 期间 M 不交出 P，「先交 P」折中在当前架构下不比 B 便宜；但工作窃取存在（co_p.c `runq_steal`，runnext 不可偷），阻塞 P 本地队列的 G 仍可被空闲 M 偷走，B 实际收益进一步缩小。维持现状，推进 5.1。
- **步骤 0–4 全量 review 修订完成（2026-12-22，设计升 v4.9，5.1 前置收口）**：逐行复读 gc_cms.c 全部并发段后按拍板落地四类修订（R-A/R-B 正确性、R-C 性能、R-D 竞争消除/文档），全部只动 cms 路径或注释，stw 行为不变：
  - **R-A（P1，seqlock 写侧 fence）**：`wb_seqlock_store` 三步写的第 1 步（nil 哨兵 release store）只约束之前的写，不约束其后的 payload 写——弱内存序目标（aarch64）上 payload 可能先于哨兵可见，扫描侧读到「旧 tag/新 payload/旧 tag」双读通过但 tag/payload 不匹配（引用→标量切换把整数当指针）。第 1、2 步之间插 `atomic_thread_fence(memory_order_release)`（标准 seqlock smp_wmb，x86 编译为空零开销）；扫描侧 `gc_mark_value` 的 payload 读改 relaxed 原子（消除 C 层数据竞争/TSan 形式竞态，双读校验兜底语义不变）。设计 §8.1/§8.2 伪码同步。x86 上不可观测，无专项单测（既有 seqlock/双读用例覆盖协议语义）。
  - **R-B（P3，ticket 结果快照）**：`gc_collect` 等待者原读 `gc.stats.last.freed`，下一周期可能已 memset 该结构（读到 0）。新增 `gc.done_freed`，`done` 发布时在 `gc.lock` 内同步快照，等待者读快照。设计 §7.4 补条目。
  - **R-C（P2，清扫一次性摘链）**：`gc_co_sweep` 原逐 span 从 partial/full 链头重扫找落后戳——每扫一个 full span 都要锁内走过整条已扫 partial 链，O(|partial|×|full|) 阻塞 `gc_refill`/`gc_span_get`。改为逐 size class **一次持锁把两链全部落后 span 摘到私有 to_sweep 链**（owner=-2），放锁逐个独占扫+归类归还（原协议不变）；G6 完备性论证不变（摘链后 central 不会再出现落后 span）。设计 §7.1 同步。新增白盒 `test_co_sweep_mixed_lists`（9 断言：落后 partial×2（含全垃圾变 empty）+落后 full+本周期戳 partial 混布，一趟全扫、戳新者不动、stats/used/nr_normal 精确、二趟不重扫）。
  - **R-D（P3，trigger 竞争与杂项）**：`minor_trigger`/`major_trigger` 收尾重算写与分配门/stw 触发读改 `CNT_GET`/`CNT_SET`（relaxed，收尾时 mutator 已在跑；读到旧值只影响触发时机一拍）；`gc_post_collect` 的 keep 改用本地 `next`（避免再读活体字段）；kick 窗口（CO_SWEEP→DONE 发布与 ticket done 发布之间跳过 kick，下次 refill 重试）写入 §9.2 与代码注释；`gc_stack_wait_scan` 自旋加 x86 `pause`/aarch64 `yield`；`_do_collect` 过期注释（"wired in step 3"）订正。
  - **P1 屏障覆盖边界（文档化，不改代码行为）**：cms 保持 opt-in（默认 stw），class+list 之外的容器写点未接屏障属步骤 6 分期边界；约束写入 `gc.h`（gc_init 前注释）与设计 §12；未接屏障写点的 debug 断言留待步骤 6 按类型接入时一并评估。
  - **验证**：三构建零 error/warning；clang `-fsyntax-only` gc_cms.c 过；白盒 cms **143/143**（+9）/span 29/gcwb 27/gc 43/shadowstack 9（release/asan cms 亦 143/143）；三套回归全绿（debug/release/asan lit 737/0 失败/1 unsupported + C 18/18·18/18·17/17）；**压力门槛三 profile ×40 = 0/480 失败**；cms≡stw 输出逐字一致（debug 4P+1P、release pressure+task_meta、asan pressure，sum=95769750）。git 只读未动。
- **步骤 5 计划修订（2026-12-22，已拍板）**：原「VERIFY+快照位图+压力脚本+基准+回填」五合一拆为 5.0–5.4，修订理由：① 压力脚本 4.5 已落地，5.2 改为补强（随机参数/输出校验/VERIFY 生效）而非新建；② 现 GCCycleStats 只有 roots/scan/sweep 耗时，无 STW-1/STW-2 停顿与回退计数，§9.1 第 4 条与停顿曲线无从测起 → 新增 5.0 统计基础设施（含 std/gc 暴露，已确认）；③ 快照位图对未接屏障容器（dict 等，步骤 6 才接）必然误报 → 5.1b 限 class+list 负载；④ 故障注入沿用零生产钩子约定，用白盒绕屏障直写实现，不加生产跳过开关；⑤ VERIFY 开关语义统一：debug 默认开、`KOALA_GC_VERIFY=0` 可关（基准隔离 B2），release `=1` 开启默认关；⑥ §14 第 2/7 项依赖步骤 6 容器改造，5.4 只回填第 3/5/8 项。子步骤清单见页首 checkbox。
- **5.0 统计基础设施完成（2026-12-22）**：为 §9.1 第 4 条回退统计与 5.3 停顿曲线补齐取数基础，stw 行为不变（新字段 stw 恒 0）：
  - **字段**：`GCCycleStats` 加 `stw1_ms/stw2_ms`（两次停顿墙钟时长，含停稳/恢复握手，GC 线程在 `gc_cms_collect` 内计量）与 `fallback` 原因码（0 无/1 压力/2 缓冲耗尽）；`GCStats` 加累计 `stw1_ms/stw2_ms`（`gc_post_collect` 累加）与 `pressure_fallbacks/buffer_fallbacks`。
  - **原因判定**：`gcwb.c` 新增 `buffer_fault` 原子标志，三处耗尽点经 `gc_wb_exhaust()` 随 `force_full` 一并置位、`gc_wb_force_full_reset` 一并复位（生命周期一致，STW-2 读到一致对）；STW-2 在 fallback_full 复位前分类，双因并存记 buffer（更罕见、更有诊断价值）。
  - **暴露**：`std/gc.get_stats` 增 4 键（stw1_ms/stw2_ms/pressure_fallbacks/buffer_fallbacks）；`KOALA_GC_DEBUG=stats` 每周期行增 `stw1/stw2/fallback`（5.3 曲线取数源）；`__gc__.kl` 文档注释、`test_std_gc.kl` CHECK 同步。设计 §9.1 补「统计落地（5.0）」段。
  - **白盒**：`test_stats_pauses_fallbacks` 15 断言——模拟唯一 mutator 停稳于 safepoint 后直驱 `gc_cms_collect` 三周期（正常/压力回退/故障注入缓冲耗尽回退），断言两停顿 >0 且含于 elapsed、回退停顿覆盖 full sweep、原因码与两计数器精确、累计逐周期对账、teardown 双标志清零、存活对象跨三周期保留。cms **158/158**（+15）。
  - **验证**：三构建零 error/warning；clang `-fsyntax-only` gc_cms.c/gcwb.c 过；三套回归全绿（lit 737/0 失败/1 unsupported + C 18/18·18/18·17/17，release/asan cms 白盒亦 158/158）；压力三 profile ×40=**0/480**；cms≡stw 三 profile 逐字一致；std/koala 库全量重建+测试 260 组 0 失败。注：`build-debug.sh` 的 install 行被注释，手工验证须用 `build/<prof>/bin/koala`（PATH 上的 `~/.local/bin/koala` 是旧安装）。git 只读未动。
- **5.1a VERIFY 完成（2026-12-22，设计升 v4.10）**：§11.1 VERIFY 落地，**定位修订**——验证设施不进正式版本：debug/asan 编译期强制（`#ifndef NDEBUG`，含正常+回退周期），release 完全编译剔除，**取消 `KOALA_GC_VERIFY` 运行时开关**（原 v4.9 的 release 分级方案作废）。
  - **实现**：`gc_verify_marked()` 不做第二次从根遍历，而用等价的全堆局部检查——「根引用皆黑 + 全堆无灰 + 每个黑块子引用非白」归纳即得「可达⇒黑」。根侧查 root_list + 每个存活 G（`kl_p_mark`）；堆侧遍历 central partial/full + large_list，跳过 FREE/age≥threshold（A3），游散灰块 panic，黑块经 `gc_verify_scan` 复用 `gc_scan_body` 在校验模式下查子引用（`gc_mark` 改断言已黑、不改色不入队）。`gc_verify_scan` 镜像 `gc_mark` 扫描资格：BYTES 与 NOSCAN 对象无堆子引用，跳过。失败用 panic（非 ASSERT）输出对象/类型/父块。调用点：`gc_remark` 末与 `gc_cms_fallback_full` 重标后，均 `#ifndef NDEBUG` 无条件。
  - **前置条件**：入口断言每个 P 的 mcache cur[] 全空（STW-2 已 flush），否则 cur[] span 对全堆遍历不可见会静默漏检——与 fallback 入口断言一致。
  - **白盒**：新增 7 断言（`test_verify_e3_pass` rooted 图+老生代 referent+浮动垃圾不改色 / `e3_missed_mark` 黑父白子 panic / `e3_gray_deque` 灰队非空 panic / `e3_stray_gray` 游散灰 panic / `full_cycle` 正常+强制回退审计干净），3 个死亡测试用 fork+SIGABRT helper。cms debug/asan **165/165**（+7）、release **158/158**（VERIFY 编译剔除）。
  - **两处缺陷已修**：① 死亡测试初版漏 `gc_flush_mcaches()`（白盒分配落在 mcache cur[]，全堆遍历看不到 → 不 panic），补 flush 镜像 STW-2 前置；② VERIFY 遍历初版漏 kind 过滤，对黑色 BYTES 块调 gc_scan_body 触发 kind==VALUES 断言（pressure/task_meta lit 抓住），补 `gc_verify_scan` 镜像 gc_mark 豁免。
  - **验证**：三构建零 error/warning；clang `-fsyntax-only` gc_cms.c/gcwb.c 过；三套回归全绿（lit 737/0 失败/1 unsupported + C 18/18·18/18·17/17）；**release nm 无 gc_verify 符号、代码无 KOALA_GC_VERIFY**；压力三 profile ×40=**0/480**；cms≡stw 三 profile ×{4,1} 逐字一致（sum=95769750，asan 无泄漏）；std/koala 库重建+测试 252 组 0 失败。git 只读未动。
- **5.1b 快照位图完成（2026-12-22，设计升 v4.11）**：§11.3 快照位图落地，与 5.1a 同口径（debug/asan 编译期 `#ifndef NDEBUG`，release 完全剔除）。**决策 B（opt-in）**：`gc.snap_enabled` 默认 0、白盒测试显式开启；步骤 6 前 dict 等未接屏障容器的 cms 变更必然误报，步骤 6 完成后改默认开；无运行时环境开关。（步骤 6 完成后于 2026-12-23 拆出 [gh-152](../issue-gh-152.md) 独立跟踪，拍板暂不解决。）
  - **实现**：旁路位图以 `HashMap` 指针成员集实现（`GCSnapNode`，entry 首成员，`mem_hash` 指针散列，`put_absent` 去重）——散列 span 地址使真 bit 数组不可行，成员语义等价；独立工作栈 `snap_stack`（动态数组，永不占 `gray_dq`）。`gc_mark` 快照分支置于颜色检查**之前**（STW-1 已置灰的根仍入位图），只记成员+压栈、不改色，与 VERIFY 分支互斥（断言）；age≥threshold（含 perm）在分支前已过滤（A3）。`gc_snapshot_build()` 于 STW-1 `gc_mark_roots_cms()` 后、CO_MARK 发布前（世界仍停）：`gc_mark_root_list()` + `kl_p_mark(gc_mark)`（E1：遍历 `sched.all` 全部存活 G，非 CO_MARK 下 `kl_g_mark` 扫 meta+栈，挂起/runq 全覆盖），再抽干独立栈复用 `gc_scan_body` 展开子引用（BYTES/NOSCAN 只记不扫）。`gc_snapshot_check()` 于 `gc_remark()` 末 VERIFY 后：位图成员凡白色即 panic（对象/类型）。**回退路径只丢弃不审计**（`gc_reset_colors` 前 `gc_snapshot_discard`）——全量置白后从当前根重标，快照垃圾合法留白，审计会误报（review 修正）。`gc_init` 复位审计状态、`gc_fini` 清理待决位图+遍历栈（asan 无泄漏）。
  - **白盒**：+6 断言——`test_snapshot_pass`（建图不改色不入队、rooted 成员入位图、老生代/浮动垃圾排除、审计通过并丢弃位图）/ `test_snapshot_missed_mark`（快照可达对象手动置白≡绕屏障直写槽位漏 shade，fork 死亡测试断言 panic，证明校验有效）/ `test_snapshot_full_cycle`（正常周期 STW-1 建+Remark 审计干净、强制回退周期丢弃位图）。cms debug/asan **171/171**（+6）、release **158/158**（编译剔除）。
  - **验证**：三构建零 error/warning；三套回归全绿（lit 737/0 失败/1 unsupported + C 18/18·18/18·17/17）；**release nm 无 gc_snap/gc_verify 符号、asan 含 gc_snap_record/build/check/discard**；压力三 profile ×40=**0/480**；cms≡stw 三 profile ×{4,1} 逐字一致（sum=95769750，asan 无泄漏）；std/koala 库重建+测试 252 组 0 失败（2 处 ❌ inst/bogus.klc 为预期负例）。注：std 门禁用安装工具链——`build-debug.sh` install 被注释，`build/debug/include/koala/runtime` 为空，新 `koalac` 以 `bin/../include` 推导头文件路径致 native 包编译失败（bytesobj.h 找不到），属已知工具链约束、非 5.1b 缺陷。git 只读未动。
- **6.1 dict entries GC 块化完成（2026-12-23，设计升 v4.16）**：§8.5/§10.2 的 dict 行落地，entries 从 malloc/realloc 改 `gc_alloc` 的 `DictEntries` 块（内部类型 `dict_entries_type`，`_mark` 按 capacity 整块扫 key/value，C1/M3；空槽 no_value 由 `gc_mark_value` 豁免）。
  - **实现**：`DictMap` 增 `owner`（逻辑宿主）与 `entries_blk`（扫描单元头），dense `entries` 指向块内 `e[]`；换块统一 `dictmap_publish_entries` → `gc_wb_store_ptr(owner, &entries_blk, b)`（shade 旧块 + release 发布，旧块本轮不 free 交 sweep）；set 原地覆盖 `gc_wb_store`、del/tombstone 与 rehash 紧凑逐槽 `gc_wb_shade`、clear/fini shade 全部 live entry；四处 `dictmap_init` 调用点传 owner；hash/fmt/foreach 用户回调前复制 key/value + `kl_gc_protect*`，回调后重验 version/indices（§10.2 回调边界）。indices 仍 malloc（纯 int32，GC 不读）。
  - **验证**：三套 gate 全绿（lit **739/0 失败/1 unsupported** ×3 + C 18/18·18/18·17/17，asan detect_leaks=1）；新回归 `test_gc_cms_dict_satb.kl` 4 RUN（cms/stw × {4,1}P @512K）全过；压力脚本新增第三负载后 `all 40` 三 profile 各基线 0/240 + 随机 0/120 = **0/1080**；cms≡stw 哨兵与三组和校验一致。
  - **§14 第 2 项计数口径已测**（results-6.1.md）：entries 块 = 48(GCLarge) + 24(DictEntries 头) + 40·cap 字节计入 GC 堆（cap32→1352 / cap64→2632 / cap256→10312 三处实测吻合），indices 不计；2000 dict × 24 entry 微基准 normal 块 2035→4039（+1 块/dict）、used 432.4KB→3.1MB；空 dict 口径不变（首次插入才分配）。
  - **一次孤立 SIGABRT 的根因（非缺陷）**：exit 134 + stdout 空 = `panic: gc: out of memory`（哨兵末尾才打印）。原负载 100 worker × 150 entry（value 为独立 heap list）在 512K 下 stw 1/20、1M 下 cms/4 1/40 OOM，**两模式皆现且约 500 次运行零 VERIFY/断言失败** ⇒ 与屏障无关。复核 `gc_cms_alloc_gate`：超 max 先 force_full 再同步等一个全新周期（`target = gc.requests` 周期开始快照，不会被在途周期顶替），仍超才 panic；满载下 GC 线程被争用饿死属真 OOM。定稿负载改「48 worker × 24 entry + 每 8 次主 dict 操作 gc.collect()」（与 pressure 同构，16 周期/跑），12/24/32 路并行各 96/192/192 次 **0 失败**。git 只读未动。
- **6.5 其余写点审计 + R6 复核完成（2026-12-23，设计升 v4.17）**：改动全在 libs native（运行时零改动），先修 mark 侧再接屏障。
  - **存量缺陷（先于屏障）**：`gc_scan`（gc.c:509）与 cms `gc_expand`（gc_cms.c:962）都只调 `tp->_mark`，无 `_nfields` 兜底；`instance_mark` 只由 `kl_new_type`（typeobj.c:108）挂载，`kl_reg_type`（native_libs.c:188）注册的静态类型拿不到 mark 回调 ⇒ 其 TValue 字段在 **stw 与 cms 两模式都漏标**。最小复现 `/tmp/gc65_native_mark.kl`：`re.compile("(?P<word>[a-z]+)")` → `groupindex.len()==1` → churn + `gc.collect()` → 再读 groupindex，debug **默认 stw** 即 `dictobj.c:80 _dict_len: Assertion (_type == &dict_type) failed`（rc=134，字典已被清扫/复用）。
  - **修复（用户拍板 B）**：给 7 个持 GC 引用的静态类型写显式 `_mark`，与 `kl_new_type` 同口径（一律靠 `_mark`，GC 不感知 `_nfields`），`_free` 配对不变：Pattern(pattern/groupindex)、Decompress(unused_data/unconsumed_tail)、BinReader(data)、Ipv4Addr/Ipv6Addr(octets)、IpAddr(v4/v6)、SocketAddr(ip)。修复后复现 rc=0。
  - **屏障（发布后覆写）**：zlib `_publish`（unused_data，3 处调用；签名收敛为 `(DecompressObject *d)`）与 `_set_tail`（unconsumed_tail，2 处）、re `_pattern_init`（pattern/groupindex）改 `gc_wb_store`，均先构造新值再屏障存储（§3.1 屏障区无 safepoint）。`eof` 为 bool 无需屏障；re 二次 init 路径当前不可从 Koala 源码触发（编译器禁止显式调 `__init__`），属防御性接入。
  - **无需改造（审计定性）**：excobj（malloc 无 GC 引用）、funcobj（code/cfunc perm）、str/bytes/tuple/slice/range（仅构造期写）、fs.File/Path、os.Process/Raw*（引用字段仅构造期写；Raw* 仅 fd+Buffer）、typeobj 槽（perm→perm）、Task.result（已 `gc_wb_store_one`）、Task.fn/args（STW-1 快照根）、fs.Stat/BinWriter/ByteOrder/Compress/BitSet/Mutex（字段皆标量或裸 C 存储）。
  - **R6 复核**：「channel 缓冲」「timer 堆」**本仓不存在**（channel 仅指 GC 栈扫描通道）记 N/A；根/perm 写点（modobj.values、DbgCbRoot.fn）由「STW-1 已 `_mark` 快照旧值 + 新值按 §3.2 必为快照可达或黑色新对象」确认**无需屏障**，设计 §3.3 A3 与 §8.5「写入永远走屏障」措辞更正为「充分而非必要」。
  - **验证**：新回归 `test/test-ut/test_gc_native_fields.kl` 5 用例 × 3 RUN（default / cms@512K·4P / stw@512K·4P）全过；三套 gate lit **741/0 失败/1 unsupported** + C 18/18·18/18·17/17；`wombat test koala` **118/118**（29 包，含 re/zlib/binary/socket）。release 首跑一次 `test-ir/test_escape.kl` FAIL（`no check strings found with prefix 'CHECK:'`）定位为外部进程在 lit 窗口内改写该未跟踪文件的竞态（mtime 19:50:44，跑结束 19:50:48；debug 跑结束 19:50:11 早于写入），重跑 release lit 741/0/1，且安装版与新 release 版 `koalac --dump=escape` 输出逐字相同 ⇒ 与本轮改动无关。git 只读未动。
  - **遗留**：socket 四类型 `_mark` 由审计 + 库自测覆盖（构造需 DNS/网络，未入 lit 以免不稳定）；6.2 hashset 粒度仍待决策（6.3/6.4 已于 2026-12-23 完成，见下）。
- **6.3/6.4 collections 元素存储 GC 块化完成（2026-12-23，设计升 v4.18）**：改动全在 collections native（运行时仅一处退出顺序修正），§8.5/§10.4 的 Stack/Deque/Queue/LinkedList 行落地。
  - **6.3 实现**：Stack `Vector vec` → `TValue *array + capacity + size`，`stack_expand` 走「`kl_gc_protect` → `gc_alloc_values` → memcpy → `gc_wb_store_ptr`」；Deque/Queue 改用新增 `collections/gcring.h` 的 `GcRing`（TValue 专用、header-only、内嵌于容器对象、带 `owner` 供 `gc_wb_store_ptr` 判色）。**M2 原则守住**：`common/ring.h`/`vector.h` 未动（sqlite3 等非 GC 消费者不受影响），`__pkg__.toml` 无需改（header-only）。
  - **6.3 关键取舍**：① pop **不 shade**——`gc_alloc_values` 块零初始化且按 `hdr->size / sizeof(TValue)` **整块容量扫描**、nil 槽跳过，故弹出残值仍在快照内；② wrap 态 `gcring_flatten` 原用 malloc 临时缓冲，改为**直接分配新块拷贝**，既去 malloc 又因新块生而为黑（§4.1）免掉拷贝屏障，旧块由发布屏障 shade；③ 三者 `_free` 删除、`_mark` = `gc_mark(array)`，fmt/`__eq__` 回调前复制 TValue。
  - **6.4 实现**：`LinkedListNode` 由 malloc/free 改 GC 对象（`OBJECT_HEAD + TValue value + next + prev`，内部类型 `ll_node_type`，`_mark` 标 value + next，无方法无 `_free`）；**去 sentinel 改 NULL 终止双向链**，节点辅助函数链尾返回 NULL。`ll_link_back/front/before` 全部改链点走 `gc_wb_store_ptr`；`ll_unlink` **先 `gc_wb_shade(node, &node->value, 1)` 再改链、绝不 free**（C4 细化：显式 shade 值不依赖节点颜色/是否重扫，比「置灰节点」更直接）；`__setitem__` 走 `gc_wb_store(node,…)`；clear 丢 first/last，shade 首节点即由其 `_mark` 沿 next 传递保留全链与全部值；**迭代器 `_mark` 补 `gc_mark(iter->cur)`**（正/反向共用 `linkedlist_iter_mark`）——cur 可能指向已 unlink 的脱链节点，不在链上须自保。
  - **验证**：三套 gate lit **743/0 失败/1 unsupported** + C 18/18·18/18·17/17（asan detect_leaks=1）；新回归 `test_gc_cms_collections.kl`、`test_gc_cms_linkedlist.kl` 各 4 RUN（cms/stw × {4,1}P @512K）全过；稳定性复跑 cms@512K 4P×20 + 1P×10 × 两文件 = **60 次 0 失败**；`wombat test koala` **118/118**（29 包）；压力脚本扩至 **5 负载**后 `all 40` 三 profile 各基线 0/400 + 随机 0/200 = **0/1800**；cms≡stw 哨兵一致。
  - **§14 第 7 项计数口径已测**（results-6.3.md / results-6.4.md）：VALUES 块 = 16 槽头 + 16·cap，容量 8→16→32 倍增 ⇒ 24 元素 cap32 ⇒ **528 B/容器**（200 容器小样本精确反推 + 2000 容器大样本交叉验证，Stack/Queue/Deque 三者一致）；LinkedList 节点 = 16 + 48 = **64 B/节点**、**每元素一块**，24 元素/表 ⇒ 1536 B，为连续存储容器 **2.9 倍**（2000 表 ×24：normal 2033→50033、used 360.0KB→3.3MB）。空容器零存储。**口径注意**：`gc.get_count()` 的 normal = `nr_normal` + 已结算 `gc.count`，小块只在 `gc_refill` 结算（gc_cms.c:397），读数前必须 `gc.collect()`。
  - **存量退出窗口缺陷（非本轮引入，已修）**：asan gate 首轮在 `test_gc_cms_exit_inflight.kl`（gh-151 回归）4P RUN 上 **2/2 次** heap-use-after-free——`gc_mark_value`(gc_cms.c:799) ← `instance_mark`(typeobj.c:75) 读到的内存由 T0 经 `vector_fini` ← `type_clear` ← `kl_fini_static_types` ← `koala_finalize`(vm.c:226) 释放。根因：`kl_fini_static_types()` 排在 `gc_quiesce()` **之前**，在途 CO_MARK 仍在扫描时类型元数据已被 main 释放；gh-151 当时只把 `gc_quiesce()` 挪到 `kl_m_stop` 之前（修死锁），漏了类型拆除。`origin/cms` 分支顺序正确（`gc_quiesce()` 在首行，注释点名静态类型清理/G 释放/stop-count 重平衡三件不得与周期重叠），按其对齐全套 gate 转绿。与容器改动无关：该负载只 `import "std/gc"`、只用 class+list，**不加载 koala_collections.so**；单跑 0/30、24 路并行 ×12 轮 0/288，仅全套 lit 争用下必现。
  - **一次自误（非产品缺陷）**：collections 回归首跑四配置全红 `BAD WORKER SUM`，定位为**镜像算式错**——把 FIFO 队列的 `push4/pop4` 当成 LIFO 抵消；实际窗口前移，幸存者是 `[8..11]+[100..103]`，和 444 而非 60。产品代码正确，修正镜像后一次全过。另修 `co` 别名冲突（`std/co` vs collections → 别名 `coll`）。git 只读未动。
  - **E2 触发次数补测（2026-12-23，设计升 v4.19）**：此前 6.3/6.4 只实测字节/块数，触发次数仅定性描述，现按 E2「每步记录 GC 触发次数与内存变化」补齐。口径 `KOALA_GC_DEBUG=stats` 数 `gc: collection #` 行、MAX=512K、显式 `gc.collect()` 驱动：collections **14/15**（cms 4P/1P）、linkedlist **16/17**、dict_satb **17/18**；stw 对照 14/15、16/17、16/18。**两模式 ±1 一致 ⇒ 存储改造对两模式同等生效（E2 成立）**；cms 在 512K 下 1–2 次压力阀回退，stw fallback 恒 0。短程微基准（500 容器建后即弃、无显式 collect）自然触发仅 0–3 周期且 `used` 跨阶段累积，再次印证 6.1「小堆回归须用显式 collect 驱动周期」。**pre/post 严格周期差需重建改造前的树（git 写操作须你执行），本轮未做**，results 中如实标注为「改造后基线」而非前后对比；6.1 周期密度亦回填 results-6.1.md。
  - **全类型 cms 验收：先不放开（用户裁定 2026-12-23）**：6.2 hashset 暂缓 ⇒ 步骤 6 未完成，§11.2 全类型 cms 验收与「全写点接入」结论**继续不放开**；**含 hashset 变更的负载一律不得纳入 cms 验收**（删除/覆写无屏障会漏标）。可纳入类型清单（class/list/dict/collections/linkedlist + 7 静态 native 类型）见设计 §12「分期边界现状」。**注释同步已完成（2026-12-23，经授权）**：`gc.h` 的 `gc_init` 前注释改为列明已接屏障类型 + **仅 hashset 未接**、其变更负载不得纳入 cms 验收、步骤 6 未完成故 §11.2 全类型验收仍关闭（纯注释改动，无功能变化）。另更正设计 §12 可纳入清单的笔误：7 个静态 native 类型实为 **re.Pattern / zlib.Decompress / binary.BinReader / socket 四地址类型**，原误写为 exc/func/mod/task/socket/re/pcre。

</details>

<details>
<summary>🐞 步骤 3 缺陷 B1/B1-R：CO_MARK 灰扫 ks 与 release_exec 竞态 + 已结束 G result 漏标（2026-12-22，A″ 已修复验证）</summary>

- [x] 修复 CO_MARK 期间 ks 灰扫读取已释放/复用的 TaskStruct 元数据（A′：STW-1 标元数据 + 灰扫跳过；A″ 细化为 stable/volatile 两半）
- [x] 修复 A′ 引入的回归 B1-R：已结束 G 的 result 在后续周期漏标（A″：kl_g_mark 恒标 result/group + finish seqlock 发布；白盒 74/74、asan 新旧压力 12/12）
- [x] 新增确定性交错回归测试（白盒 test_g_meta_stw1 / test_g_meta_co_mark_skip）+ 对象返回值压力 lit（test_gc_cms_task_meta.kl，正是它抓住 B1-R）
- [x] 复核 finish() 写 t->result：新值无需着色（快照可达或 black-new），双读 tag 兜撕裂写；但**后续周期** result 是旧引用，必须被扫到（见 B1-R）

---

### 详细描述

**现象**：asan 二进制跑 `/tmp/cms_stress3.kl`（200 task × list 变更 + 共享 list + 周期 gc.collect，`KOALA_GC_MODE=cms KOALA_GC_MAX=512K KOALA_THREADS=4`）间歇 SEGV，6 次复现 2 次；debug/release 同脚本全过（复用内存恰好未踩脏时不崩）。

**asan 报告**（/tmp/asan_run_4.log）：`SEGV on unknown address, READ`，rax=0xffffffff00000020（垃圾 TValue 载荷被当对象指针）。栈：`gc_mark_value(gc_cms.c:603) ← kl_g_mark(vm.c:43, 扫 t->args[i]) ← gc_scan_body ← gc_scan_one ← gc_scan ← gc_co_mark ← gc_cms_collect`（GC 线程 T1）。

**根因**（时序）：
1. STW-1 经 `kl_p_mark` 遍历 sched.all，**所有**存活 G 的 ks 都 `gc_mark(ks)` 入灰队（运行中 G 的栈当场扫、置 epoch；挂起 G 留给双通道）。
2. CO_MARK 期间某 G 完成：`finish()` 写 result → 调度器 `release_exec()` → `gc_stack_wait_scan(ks)` **只自旋 gc_scanning（栈认领标志）**；栈已在 STW-1 扫过，gc_scanning==0 立即返回 → `co_clear_call()` **free(t->args)**、fn/nargs 清零（co_g.c:64-70，args 是 malloc 的 mm 内存，co_g.c:59）。
3. GC 线程此后才从灰队弹出 ks → `kl_g_mark` 读 t->nargs/t->args → 悬垂指针指向已被其他线程复用的 malloc 块 → 垃圾 TValue → SEGV。

**结论**：gc_epoch 认领协议只保护**栈区**回收，不保护经灰队扫描的 **TaskStruct 元数据**（fn/args）。`gc_stack_wait_scan` 等不到「尚未开始的灰扫」。**订正**：`finish()` 写 t->result 是新值（快照可达或 black-new），当周期不构成漏标；真正的隐患在**后续周期**——result 成为旧引用后必须被灰扫标到（见 B1-R）。

**影响范围**：仅 cms CO_MARK；stw 全停扫描无此竞态。触发模型重构（本轮 A/B 步骤）本身验证有效，与此缺陷无关。

### 修复方案

**建议测试**（先补测试再修，待批）：
1. 白盒交错测试（test_gc_cms.c）：构造 ks + malloc args（含对象引用），STW-1 灰化 ks 后模拟 release_exec 释放 args，再 gc_scan_one(ks)，断言不读已释放内存且引用经正确通道标灰。
2. lit 压力：task 返回**对象**（list）+ 512K 4P，覆盖 result 漏标隐患。

**候选策略**（倾向 A）：
- **A. 元数据扫描移入停稳/认领通道**：CO_MARK 下 `kl_g_mark` 跳过 fn/args/result（只留稳定字段）；STW-1 对运行中 G 同步标元数据（世界已停）；`gc_stack_scan_claimed` 认领内补标元数据（认领 CAS 与 finish/release_exec 经 sched.lock 配对，冻结期元数据稳定）；Remark 全量 kl_g_mark 兜底 CO_MARK 期间 finish 写入的 result（停稳安全）。spawn 期 G 的 fn/args 由黑 TaskObject + 快照覆盖（gc_g_spawn_epoch 注释既定语义）。
- **B. 认领协议扩展到灰扫**：GC 弹 ks 时 CAS 认领、扫毕置 epoch，release_exec 等 epoch 追上；需防 sched.lock 持锁自旋死锁，改动面大。
- **C. args 延迟释放到周期末**：侵入调度器生命周期，否决。

### A′ 实施与回归 B1-R（2026-12-22）

**A′ 已实施**（简化版 A，无需认领/Remark 兜底）：新增 `gc_g_mark_meta`（gc_cms.c，声明 gc.h）标 fn/args/result/group；STW-1 `gc_mark_g_root_cms` 对**每个**存活 G 调用（kl_p_mark 遍历 sched.all，世界已停）；vm.c `kl_g_mark` 在 CO_MARK 下跳过全部元数据与栈。白盒先红（3 败）后绿（68/68），debug/release/asan 编译零警告。

**但对象结果 lit（test_gc_cms_task_meta.kl）抓住 A′ 回归 B1-R**：cms 2P/4P 确定性崩（3/3，`kl_call_slot: Assertion 'tp' failed`，slot=10=SLOT_LEN），1P 过、JIT=0 仍崩、int 结果变体过。gdb：self 指向 48B ListObject，_type=0、_nfields=0xDBDB…（gc_cms.c:529 sweep 毒化）、color=WHITE——**结果 list 被清扫**。

**B1-R 根因**：`finish()` 把已结束 G 的 ks 移出 sched.all → **后续周期** STW-1 的 kl_p_mark 不再访问它；ks 仅经 TaskObject 可达，CO_MARK 灰扫时 A′ 跳过全部元数据 → `t->result` 这个**旧引用**（颜色已重置为白）无人标记 → sweep 释放。A′ 的「result 是新值、快照覆盖」论证只对 finish 发生的**当周期**成立。修复前灰扫读 result 恰好覆盖此路径（result 从不被 co_clear_call 释放/清空，真正危险的只有 fn/args/nargs）。

**A″ 已实施并验证（2026-12-22）**：
- `gc_g_mark_meta` 拆为两半：**`gc_g_mark_stable`**（result/group，任何阶段安全）+ `gc_g_mark_meta`（仅 fn/args/nargs，停稳专用）；STW-1 两者都调；vm.c `kl_g_mark` 恒调 stable，fn/args/栈仍仅停稳扫。
- **finish 发布加固**：新增 `gc_wb_store_one`（gc_cms.c：CO_MARK 下走 §8.1 seqlock 三步写，否则普通写；gc.c stw 版普通写替身），`finish()` 改用它发布 result，消除与双读的理论撕裂窗口。
- 白盒同步：guard mirror 改为 stable+条件 meta；poison 只设 fn/args，result/group 用真值并断言 CO_MARK 下被标；新增 `test_g_result_finished`（已结束 ks 不在 all_g、result 白对象经灰扫必黑 + store_one 两态发布）。**74/74 全过**。
- 验证：lit cms 4P×3 / 1P / stw 4P / variantB / 旧压力全过；release lit+C 18/18 全绿；asan lit 737 过/0 失败/1 unsupported、C 17/17，**新旧压力脚本各 6 次全过（B1 的 SEGV 与 B1-R 的断言均消失）**。debug lit 偶发 B3（见下块，与本修复无关）。
- **review 确认（2026-12-22）**：① `task.group` 全库无写点（仅 gc_cms.c 标记读，恒 NULL，空操作安全）；② ks 每次 spawn 经 `gc_alloc` 新分配、无复用池，`gc_wb_store_one` 的「旧值 nil」前提成立；③ `gc_wb_store_one` 经拍板**保留**（协议统一、消除 UB，不依赖旧 payload 为 0 的隐含前提）；④ 命名拍板 `gc_wb_store_new`→**`gc_wb_store_one`**（与 `gc_wb_store` 对仗：后者带扫描单元 blk，前者单槽、旧值 nil 免 shade 免查 blk）。

</details>

<details>
<summary>🐞 步骤 3 缺陷 B3：周期末 mcache 不变量断言位于世界恢复之后（2026-12-22，已修复）</summary>

- [x] 把 `gc_cms_collect` 末尾的 `mc->cur[sc] == NULL` 断言块移到 `gc_start_world()` 之前（停稳区内）

---

### 详细描述

**现象**：A″ 验证轮 debug lit（22 并发 worker）中 `test_gc_cms_pressure.kl` 偶发失败：`gc_cms.c:1662: gc_cms_collect: Assertion 'mc->cur[sc] == NULL' failed`（exit 134）。单独重跑同脚本 6/6 全过；同轮 release lit 全过。

**根因**：该 `#ifndef NDEBUG` 不变量检查块位于 `gc_switch(GC_DONE)` + `gc_start_world()` **之后**。世界已恢复，mutator 可立即分配并经 `gc_refill` 重填 `mc->cur[sc]`，与 GC 线程的断言遍历竞态。检查本身语义正确（STW-2 `gc_flush_mcaches` 后所有 cur 应为 NULL），但**放置位置错误**：必须在停稳区内（sweep 之后、`gc_start_world` 之前）检查。lit 高并发负载下 GC 线程易被抢占，窗口放大才偶发；与 A″ 改动无关（A″ 只动标记与 finish 发布，不触 mcache）。

**最小复现**：lit 并发跑 `test_gc_cms_pressure.kl` 多轮（本轮 738 中 1 次命中）；单进程难复现（窗口微秒级）。

**影响范围**：仅 debug 断言误报，无功能缺陷；release/asan（NDEBUG）不受影响。

### 修复方案

把断言块整体移到 `gc_remark()/gc_sweep()`（或 fallback）之后、`gc_switch(GC_DONE)` 之前——世界仍停稳，检查不变量成立且无竞态。纯位置移动，零逻辑改动。

**溯源**：断言从 stw `_do_collect`（其 `gc_start_world` 在调用方 `gc_thread_main`，断言天然在停稳区）照搬到 `gc_cms_collect` 时，后者自管两次停顿、`gc_start_world` 在函数内部，照搬位置落到了恢复之后。stw 路径断言位置正确，无需改。

**已实施（2026-12-22）**：断言块移至 sweep/fallback 之后、`gc_switch(GC_DONE)` 之前，附 B3 注释。验证：debug 回归连跑 3 轮 + release + asan + 新旧压力各 6 次（结果见进展）。

</details>

<details>
<summary>🐞 步骤 4 缺陷 B4：gc_alloc_block 入口断言多加载跨过 CO_SWEEP→DONE 并发翻转误报（2026-12-22，已修复）</summary>

- [x] 把 `gc_alloc_block` 入口的三次独立 `GC_STATE_GET()` 断言改为单次快照后断言（消除跨合法并发翻转的误报）

---

### 详细描述

**现象**：4.4 验证轮 asan 压力 `/tmp/cms_stress3.kl`（cms/512K/4P）间歇 abort，频率约 1/40~5/100；debug 压力 18/18 全过、cms≡stw 等价全过。断言均为 `gc_cms.c: gc_alloc_block: Assertion 'state==GC_DONE || state==GC_CO_MARK || state==GC_CO_SWEEP' failed`。gdb 下不复现（ptrace 改变时序）。

**根因**（插桩实证）：旧断言对 `_Atomic gc.state` 做**三次独立原子加载**（`GC_STATE_GET()==DONE || GC_STATE_GET()==CO_MARK || GC_STATE_GET()==CO_SWEEP`）。cycle 尾部 `gc_co_sweep()` 后 `gc_switch(GC_DONE)` 是**并发合法翻转**（mutator 仍在跑、无 STW）。翻转落在三次加载之间时：l1=CO_SWEEP(≠DONE)、l2=DONE(≠CO_MARK)、l3=DONE(≠CO_SWEEP) → 三项全假 → 误报 abort。短路加载插桩 ×100 命中 5 次，现场全部 `l1=CO_SWEEP l2/l3=DONE active=0 nstopped=1`（**active=0 世界运行、nstopped 远未到 4**）——铁证非 STW 期分配。

**排除**：先前怀疑的 `safepoint_slow` 停稳计数竞态被证伪（GC-RACE/GC-OVERCOUNT 插桩 0 命中）；非 4.4 的 GC 逻辑回归，是既有断言写法缺陷，4.4 改变尾部时序使潜伏误报以 ~5% 暴露。stw 模式 `gc.c` 用单次加载 `ASSERT(gc.state==GC_DONE)`，无此问题。

**影响范围**：仅 debug/asan（NDEBUG 关）断言误报 abort；release 不受影响。无功能缺陷、无内存损坏。

### 修复方案

`gc_alloc_block` 入口改**单次快照**后断言：`GCState state = GC_STATE_GET(); ASSERT(state==GC_DONE || state==GC_CO_MARK || state==GC_CO_SWEEP);`。分配合法性由单一时刻决定，三个合法态都是「mutator 可分配」，快照落任一态皆正确；CO_SWEEP→DONE 翻转不改变分配合法性。真正的停稳安全由安全点协议保证，非此断言。

**教训**：① 对并发翻转的状态做多次独立加载的断言会误报（已确认 gc.c/gc_cms.c 无其它同款多加载断言）；② ×6 压力样本捕获不到 ~5% 时序竞态，步骤 4 验收 asan 压力门槛应提到 **×40+**。

**已实施（2026-12-22）**：单次快照断言 + 注释。验证：asan cms_stress3 ×200 = 0 失败（修复前 ~5/100）；白盒 cms 112/span 29/gcwb 27/gc 43；三套回归全绿；debug+asan 压力 18/18×2；cms≡stw 三 profile 一致。

</details>


<details>
<summary>🔎 步骤 0.4 审计</summary>

- **issue 158 帧残留**：`kl_frame_clear_stale`（eval.c:308）nil 化 `[old_end,new_end)` 增长槽（TAG_NIL==0）；解释器 `_new_frame`（341）与 JIT 内联帧建立共用（307 注释）。尾调用 `ext_tailcall`/`local_tailcall`、JIT `kl_jit_tail_call`/`kl_jit_tail_continue` 复用帧界；**步骤 2.2 JIT 审计已确认**：`emit_frame_clear`（jit.c:1692）按 `callee->nlocals+max_call_args − caller->max_call_args` 增量 nil 化增长槽（≤32 槽内联 tag 清零、更大调 `kl_frame_clear_stale`），覆盖直接/自/尾调用路径。
- **S4 无 P native/syscall**：os.c/fs.c 阻塞 syscall 包于 `kl_enter_safepoint`/`kl_leave_safepoint`（os.c:136/140 等），G 被视为已停 mutator，栈冻结，经 gc_epoch 惰性通道扫描。前提成立。
- **S5 模块根**：模块 `gc_alloc_perm_obj(m,1)`（modobj.c:672）为 perm root 入 root_list；`module_mark`（62）每次回收扫 `m->values` 全局。前提成立。
- **B1 nil payload=0**：`nil_value=(TValue){.tag=TAG_NIL,.ival=0}`（object.h:133），TAG_NIL==0；`is_ref` 判 tag==TAG_OBJECT，nil 非 ref → shade(nil) 空操作。前提成立。
- **R6 持 TValue 结构**：list/deque/queue/dict 的 TValue 存于 GC VALUES 块（gc_mark_value 扫描），class 字段 TValue 内联对象；步骤 2/6 写点接屏障。

</details>

---

### 修复方案

<details>
<summary>🛠 实施步骤</summary>

**步骤 0：前置准备（stw 行为不变）**

| 子步 | 内容 | 文件 | 验收 |
|---|---|---|---|
| 0.1 | 新增 `gc.mode` 并解析开关（默认 stw）；`gc.state` 改 `_Atomic` 六态，stw 只用 DONE/FULL | gc_cms.c、gc.h、CMakeLists.txt | 三套回归通过 |
| 0.2 | `GCHeader.color` 访问封装宏（stw 普通读写 / cms 原子读写，A4）；全部 `hdr->color` 改走宏 | gc_cms.c | 生成代码不变，回归通过 |
| 0.3 | 公开 API 精简为 `gc_init`/`gc_ready`/`gc_fini`；`gc_stop`/`gc_quiesce` 转内部 `_gc_stop`（quiesce 断言空闲+永久关门并入）；`gc_fini` 内部按 fast-exit 跳过堆遍历，vm.c 退出统一调 `gc_fini`；gc.h 移除 `gc_stop`、新增 `gc_ready` | gc_cms.c、gc.h、vm.c | 回归通过 + 退出单元测试 |
| 0.4 | 只读审计写入 issue：尾调用/JIT 帧残留（issue 158）、无 P native/syscall（S4）、模块在 root_list（S5）、nil payload=0（B1）、R6 持 TValue 结构 | — | 审计结论入 issue |
| 0.5 | GC_FULL 也执行 `cycle++` 并维护 span/大对象 sweep_epoch（uint32_t，M5） | gc_cms.c、gcspan.h | 回归通过 |

**步骤 1：WBCache 基础设施（新文件，cms 之外不调用）✅**

| 子步 | 内容 | 文件 |
|---|---|---|
| 1.1 ✅ | P-local 256 槽 WBCache + 全局 filled 队列 + 空闲池，队列锁禁嵌套（malloc/free 锁外） | gcwb.c/h（新） |
| 1.2 ✅ | `force_full` 原子标志（周期内单调，置 gcwb.c）+ 故障注入钩子；gc.c 消费留步骤 3/4 | gcwb.c |
| 1.3 ✅ | 单元测试：提交/还池/复用/耗尽置位 force_full/单调（27 断言） | test-c/test_gcwb.c |

**步骤 2：屏障原语 + class + list（其他容器移步骤 6）**

| 子步 | 内容 | 主要文件 |
|---|---|---|
| 2.1 ✅ | `gc_wb_store/_ptr/_shade/_shade_ptr`、seqlock 写、`gc_wb_values_store/gc_wb_values_move`；非 CO_MARK 退化普通写 | gc_cms.c、gc.h、gcwb.c/h |
| 2.2 ✅ | class `OP_SET_FIELD` 解释器+JIT 统一 `gc_wb_store(inst,…)`；JIT helper `kl_jit_set_field`（eval.c，非 rc_aware→循环 rc_flush，删内联 store）；M4 审计：JIT 内联堆字段写仅 emit_set_field，global_set 写 perm 根豁免，native 无 fields 直写绕过 | vm_ops.h、jit.c、jit.h、eval.c |
| 2.3 ✅ | list 全写点接入（22 处，全在 listobj.c，解释器/JIT 经 native 方法）：P 换 array（expand/clear）`gc_wb_store_ptr`；S 单槽（append C2/prepend/setitem/extend×3/set_slice×5/insert/reverse 交换）`gc_wb_values_store`；M 搬移（prepend/extend×2/set_slice×2/insert/pop 中/remove/delete/sort）`gc_wb_values_move`；D delete 移除区间先 `gc_wb_shade`（防目标区间短于移除区间漏 shade）；F 新建初始化（新黑块）豁免。扫描单元=array 块（A2/C3），容量内 append 覆盖共享视图（C2）；pop 头/尾仅移 start/end（值仍在整块容量扫描内+返回为根）免屏障；无外部直写绕过点 | listobj.c、test_gc_cms.c |

class 字段内联、list 数组本就是 GC VALUES 块，**只接屏障、不改存储**，stw 零改动成立。每子步带记录级单元测试。

**步骤 3：并发标记状态机（cms 首次真正并发）**

| 子步 | 内容 |
|---|---|
| 3.1 ✅ | cms 下 `gc_scan_one` 扫完才 release 置黑（A1）；stw 保持先黑后扫（`gc_scan_body` 拆分） |
| 3.2 ✅ | STW-1 `gc_mark_roots_cms`（root_list+全局+仅运行中 ks 栈置 epoch）；`gc_co_mark` 展开灰队+消费 filled 记录+扫冻结栈 |
| 3.3 ✅ | `KoalaState.gc_epoch/gc_scanning`；`kl_g_claim_frozen`（sched.lock 内 CAS 认领）+ GC 线程通道 `gc_stack_scan_claimed` + 切入通道 `gc_stack_scan_switch_in`（shade 入 P buffer）+ `release_exec` 等待；`kl_g_mark` 并发不扫栈；spawn `gc_g_spawn_epoch` |
| 3.4 ✅ | `gc_mark_value` CO_MARK 双读 tag+acquire fence（§8.2），nil 哨兵/变 tag 跳过；stw 普通读 |
| 3.5 ✅ | `gc_remark` 收齐 filled+partial→标记扫描增量→排空灰队→扫漏网 ks→cycle++；CO_MARK 终止含 S1+50ms 等待上限（B3）；`gc_cms_collect` 编排 STW-1/CO_MARK/STW-2，force_full/超 max 回退 `gc_cms_fallback_full`（丢弃+复位色+全量）；清扫暂 STW（步骤 4 并发） |
| 3.6 ✅ | 确定性交错单测 A1（扫后置黑序+灰中途 shade）/A2（黑宿主白 array，2.3 已覆）/C2（切片别名容量内 append）+ CO_MARK 排空 + Remark 消费；C1（dict）延步骤 6。c_gc_cms 43 断言 |

**步骤 4：并发清扫与回退（review 修订，设计 v4.7 §7）**

| 子步 | 内容 |
|---|---|
| 4.0 ✅ | 设计修订：R1 GC 线程取走式清扫（不得留链放锁 free）+ R2 实时原子计数禁整体覆写（count 清零移 Remark）+ R3/G1 大对象与空 span 分配盖 epoch + G2–G7（重入防护/归类锁序/force_full 语义/B3 断言随迁/on_free 线程上下文）写入 §6/§7 |
| 4.1 ✅ | 基础设施（行为不变）：`gc_span_get` 加 epoch 参数；大对象分配盖 `sweep_epoch`；计数改原子增减（删收尾 CNT_SET 覆写）；`gc_free` 拆锁内摘除/锁外释放。STW 清扫保留，三套回归确认无回归 |
| 4.2 ✅ | GC 线程取走式并发扫小对象（`gc_co_sweep`：摘下→独占扫→归类归还）；Remark 发布 CO_SWEEP 恢复世界；收尾 DONE；B3 断言移 Remark 末；`gc_span_get` 临时同周期过滤（4.3 换 sweep-on-take）；大对象清扫暂留 STW（4.4 并发化） |
| 4.3 ✅ | sweep-on-take（gc_span_get 锁内 as-is 摘链 + gc_refill 锁外独占整 span 扫）+ G2 重入防护（内层 cur 不覆写、外层 span 归还 central；debug 钩子深度断言，契约入 gc.h）+ stats 清扫字段原子化（R2 mutator 参与） |
| 4.4 ✅ | 大对象并发清扫（`gc_co_sweep_large`：gc.lock 内批量游标摘链 GC_LARGE_BATCH=8/SCAN=64、锁外 free + sched_yield）；判定/释放抽共享件 `gc_large_sweep_one`（先 epoch 后颜色）/`gc_large_sweep_free`（钩子+stats+release+CNT_SUB 全锁外），STW/full 回退复用；删 Remark 处 STW 大扫；附 `GC_LARGE` 宏参数名卫生修复 + 既有断言多加载 straddle 误报修复（见缺陷块） |
| 4.5 ✅ | 回退/gc.collect/G4 语义复核（§9.1/§9.2/G4 均成立）+ 白盒 `test_fallback_full`（13 断言）/`test_g4_force_full_persists`（4 断言），cms 129/129；fallback 入口 cur[] 全空 debug 断言；压力门槛脚本 `test/stress/gc_cms_stress.sh` 三 profile ×40 = 0/160；cms≡stw 三 profile 一致；M6 阻塞 M 简化已拍板不另立 issue |

**步骤 5：验证与基准（2026-12-22 修订为 5.0–5.4，cms 负载限 class+list）**

修订要点：压力脚本 4.5 已落地，5.2 改补强；停顿/回退统计先行（5.0，含 std/gc 暴露）；
快照位图对未接屏障容器（dict 等）必然误报，5.1b 限 class+list；故障注入用白盒绕屏障
直写，零生产钩子；VERIFY 开关统一为 debug 默认开（`KOALA_GC_VERIFY=0` 可关）、
release `=1` 开启默认关；§14 第 2/7 项依赖步骤 6 容器改造，移步骤 6。

| 子步 | 内容 |
|---|---|
| 5.0 ✅ | 统计基础设施：`GCCycleStats` 加 `stw1_ms/stw2_ms/fallback` 原因码，`GCStats` 加累计停顿与 `pressure_fallbacks/buffer_fallbacks`（gcwb `buffer_fault` 随 force_full 同置同复位，STW-2 复位前分类）；`std/gc.get_stats` +4 键、`KOALA_GC_DEBUG=stats` 每周期行暴露；白盒 `test_stats_pauses_fallbacks` 15 断言（cms 158/158），三套全绿、压力三 profile ×40=0/480、cms≡stw 一致 |
| 5.1a ✅ | VERIFY（debug/asan 编译期强制 `#ifndef NDEBUG`，release 完全编译剔除，无运行时开关）：E3 三断言（过滤 perm/age/BYTES/NOSCAN、Remark 末与回退后无灰、黑对象子引用非白）；全堆局部检查「根皆黑+无灰+黑块子引用非白」归纳等价「可达⇒黑」，复用 gc_scan_body 校验模式；入口断言 mcache 已 flush；白盒 +7（3 fork 死亡测试）cms debug/asan 165、release 158 |
| 5.1b ✅ | 快照位图（debug/asan 编译期、release 剔除，opt-in `snap_enabled` 至步骤 6，决策 B）：HashMap 指针集作旁路位图 + 独立遍历栈 + `gc_mark` 快照分支置于颜色检查前；STW-1 建位图（E1 扫全部 G 栈）/ Remark 末审计「快照可达⇒已标记」/ 回退只丢弃不审计（reset_colors 后快照垃圾合法留白）；白盒 +6（含 fork 故障注入死亡测试）cms debug/asan 171、release 158 |
| 5.2 ✅ | 压力脚本补强（2026-12-22）：双相位——确定性基线（512K/{4,1}P/percent100，保 0/480 历史可比）+ 种子化随机（KOALA_GC_PERCENT 50–200 / MAX 512K–2M / THREADS 1–4，第 3 参 seed 默认 146 可复现，逐次 random_manifest.txt 留档）；每次运行校验退出码 + 输出 sentinel（pressure「stress ok」/ task_meta「task meta ok」，负向对照成立）；VERIFY 编译期自动生效（release 无）。随机相位暴露存量栈扫描竞态 → gh-150 已修复（kl_g_claim_frozen CAS 后复检 gc_epoch）；门槛三 profile ×40 基线 0/480 + 随机 0/240 = 0/720。gh-150 确定性白盒回归 test_claim_stale_epoch（kl_g_claim_try 提取至 vm.h 语义不变，10 断言，负向对照成立，cms debug/asan 181·release 168，设计 v4.13） |
| 5.3 ✅ | 基准（2026-12-23，release + 关位图 B2）：`test/test-bench/gc/run_gc_bench.sh` 矩阵 26 运行全过，原始数据留档 `test/test-bench/gc/results-5.3.md`，设计 §11.2.1 回填曲线/回退率/吞吐。A1 停顿 vs 活堆（10K/50K/100K/200K）：cms pause_mean 0.054/0.077/0.079/3.970ms vs stw 1.349/2.067/4.091/7.319ms；A2 vs 挂起 G（0/200/1000/4000）：cms 0.027/0.026/0.081/6.317ms vs stw 1.216/1.322/2.130/8.256ms——并发 régime cms 停顿 0.03–0.08ms 较 stw 低 25–50× 且随堆/G 基本持平（验收 D-1 成立），200K/4000G 触发压力阀回退（f1=2/4）停顿升向 stw（无 pacing，预期）。B 压力回退率（4P）：2M 133/133、512K 800/800 全回退（小堆 minor≈major）。C 吞吐 cms≈stw，JIT helper field_write 较解释器快约 2.5×。**期间发现并修复 cms 退出挂起 gh-151**（在途异步周期 STW 握手与 gc_fini_fast join 死锁，gc_quiesce 于 kl_m_stop 前排空；C 白盒 test_gc_quiesce_drain 7 断言 + lit test_gc_cms_exit_inflight.kl 1/4P，debug ×150=0 挂起，三套全绿 lit 738/0/1·cms 188/175，压力 0/720、cms≡stw 6/6 SAME，设计升 v4.14） |
| 5.4 ✅ | 测量回填 §14 第 3/5/8 项（2026-12-23，设计升 v4.15，留档 test/test-bench/gc/results-5.4.md + §11.2.2；零生产/测试代码改动：callgrind 指令计数 + gdb tbreak 开 snap）：项 3 release nm gc_verify/gc_snap 0 符号复核，debug VERIFY 参考成本 gc_verify_marked inclusive 3.70% 全程序指令（≈0.28ms/周期 @10K live，约 debug stw2 均值 1/3，随活堆增长）；项 5 stw jit1 kl_jit_set_field 21.0 Ir/写（16.8M 调用）≈1.96ns/写 = field_write 单写成本主体，cms 活跃屏障仅 +0.7–2.4%，jit0 5.19ns/写（JIT+helper 2.6×），内联开关检查/直存快路径列后续优化；项 8 S1 上限 GC_S1_WAIT_MS=50.0 维持（scan 峰值 release 4.609ms/debug 7.638ms，≥6.5× 余量未触顶），snap-on debug STW-1 均值 0.42–0.77ms/峰值 2.0–3.4ms（较 off +0.3–0.5ms，B2 不入生产基准）。第 2/7 项移步骤 6。步骤 5 全部完成 |

**步骤 6：其他容器与写点（机制步骤 3–5 完成后）**

| 子步 | 内容 | 主要文件 |
|---|---|---|
| 6.1 ✅ | dict entries 改可扫描块 `dict_entries_type`（C1）+ 屏障（2026-12-23，设计升 v4.16，留档 results-6.1.md；三套 gate lit 739/0/1、压力 0/1080、§14 第 2 项计数口径已测） | dictmap.c、dictobj.c |
| 6.2 | hashset：**暂缓**（遍历顺序不处理，开放寻址改造排除；GC_BYTES 存储的 cms 屏障待后续决策） | src/objects/hashset.c |
| 6.3 ✅ | stack/deque/queue 容器内换 VALUES 块（新增 `GcRing`），整块容量扫描、pop 免 shade（2026-12-23，设计升 v4.18，留档 results-6.3.md；528 B/容器） | collections native |
| 6.4 ✅ | linkedlist 节点改 GC 对象 + NULL 终止链（去 sentinel），改链走 `gc_wb_store_ptr`、unlink 先 shade 值不 free（2026-12-23，设计升 v4.18，留档 results-6.4.md；64 B/节点） | linkedlistobj.c |
| 6.5 ✅ | 其余写点：excobj/funcobj/modobj/TaskObject/libs native + R6 运行时结构复核（2026-12-23，设计升 v4.17，留档 results-6.5.md；修 7 个静态 native 类型漏标） | objects/*.c、libs native |

6.1–6.4 是两模式都生效的存储改造（E2），每步记录 GC 触发次数与内存变化；完成后放开全类型 cms 验收（§11.2）。

</details>

<details>
<summary>🧪 验证</summary>

每步 `./build-debug.sh` 全量编译安装 + `./test-debug.sh`/`./test-release.sh`/`./test-asan.sh` 全量回归（nohup 后台 + 轮询）；`source env.sh` 设环境。stw 默认路径每步原样通过。步骤 3 确定性交错测试覆盖 A1（扫描中途覆写未扫槽）、A2（ListObject 黑但 array 未扫删元素）、C1（dict resize 换块保护 + entries 未扫完单槽写）、C2（切片别名容量内 append）。步骤 5 停顿基准须关闭快照位图（B2）。

</details>

<details>
<summary>⚠️ 风险与停止点</summary>

- **分期安全边界**：步骤 6 完成前，dict/hashset/collections/linkedlist 写点未接屏障，SATB 会漏标；步骤 3–5 的 cms 测试/VERIFY/快照位图/压力负载一律限 class+list 变更，含其他容器的负载等步骤 6。默认 stw 全程不受影响。
- **6.1/6.2**：容器改造改变 stw 默认路径行为，回归不过即停。
- **步骤 3**：并发 bug 先补交错测试再修。
- 任何断言失败/asan 报错：立即停止，记录 `issues/`，等指示。

</details>

<details>
<summary>🔗 关联</summary>

- 设计文档：`docs/koala_gc_cms.md` v4.9（步骤 4 review 修订 R1–R3/G1–G8；4.3 sweep-on-take 实现对齐；步骤 0–4 全量 review 修订 R-A–R-D）。
- issue 158：帧残留（`vm_clear_grown`，已修，步骤 0.4 复核尾调用/JIT 覆盖）。
- 实验分支 `origin/cms`（62914525，Dijkstra 路线，不合入，吸收工程件）。
- GitHub: zhuguangxiang/koala-lang#146。

</details>