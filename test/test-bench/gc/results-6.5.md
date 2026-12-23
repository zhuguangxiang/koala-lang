# gh-146 6.5 其余写点审计 + R6 运行时结构复核（含静态 native 类型漏标缺陷）

date: 2026-12-23, host: Linux 7.0.0-48-generic（22 核）
bin: build/debug/bin/koala、build/release/bin/koala、build/asan/bin/koala
原始日志: /tmp/gc65_*.log（易失；关键结论以本文件与设计 §8.5/§10.4 为准）

改动范围（生产代码全部在 libs native，**运行时零改动**）：

- `libs/koala/re/native/re_shim.c`：`pattern_type._mark`（pattern/groupindex）；
  `_pattern_init` 的 pattern/groupindex 改 `gc_wb_store`
- `libs/koala/zlib/native/decompressobj.c`：`decompress_type._mark`
  （unused_data/unconsumed_tail）；`_publish`/`_set_tail` 改 `gc_wb_store`
  （`_publish` 签名收敛为 `(DecompressObject *d)`，三处调用同形）
- `libs/koala/binary/native/reader.c`：`binreader_type._mark`（data）
- `libs/koala/socket/native/socket.c`：Ipv4Addr/Ipv6Addr/IpAddr/SocketAddr
  四类型 `_mark`

新增回归：`test/test-ut/test_gc_native_fields.kl`（5 用例 × 3 RUN：
default / cms@512K·4P / stw@512K·4P）。

## 缺陷：静态 native 类型无 `_mark`，字段永不追踪（先于屏障问题）

**现象**：`re.compile("(?P<word>[a-z]+)")` 后 `groupindex.len()==1`，制造分配
压力 + `gc.collect()` 再读 `groupindex`，debug 构建 **默认 stw 模式**即崩：
`dictobj.c:80 _dict_len: Assertion (_type == &dict_type) failed`（rc=134），
字典已被清扫/复用。

**根因**：`gc_scan`（gc.c:509）与 cms `gc_expand`（gc_cms.c:962）都**只调
`tp->_mark`**，没有按 `_nfields` 的兜底扫描；`instance_mark` 只由
`kl_new_type`（typeobj.c:108，heap 类）挂载，经 `kl_reg_type`
（native_libs.c:188）注册的静态类型拿不到任何 mark 回调。于是这些类型的
TValue 字段在 **stw 与 cms 两模式下都漏标**——不是 cms 屏障缺口，而是存量
追踪缺口；在漏标字段上加屏障没有意义，故先修 mark 侧。

**最小复现**：`/tmp/gc65_native_mark.kl`（易失），等价于新回归的
`test_pattern_fields`：compile → churn(20000 次字符串拼接) → `gc.collect()`
→ 读 `groupindex.len()` / `groupindex.get("word")`。

**修复（用户拍板 B 方案）**：给每个持 GC 引用的静态类型写显式 `_mark`，
**不**在 `gc_scan`/`gc_expand` 增加 `_nfields` 兜底扫描（与 `kl_new_type`
同口径：一律靠 `_mark`，GC 不感知 `_nfields`）。`_free` 配对保持不变。

| 类型 | 文件 | 追踪字段 | 非引用字段 |
|---|---|---|---|
| `Pattern` | re_shim.c | pattern(str)、groupindex(dict) | groups/flags(int) |
| `Decompress` | zlib/decompressobj.c | unused_data、unconsumed_tail(bytes) | eof(bool) |
| `BinReader` | binary/reader.c | data(bytes) | endian/pos(int) |
| `Ipv4Addr`/`Ipv6Addr` | socket/socket.c | octets(bytes) | — |
| `IpAddr` | socket/socket.c | v4、v6(obj) | is_v4(bool) |
| `SocketAddr` | socket/socket.c | ip(obj) | port(int) |

修复后最小复现 rc=0、`after len: 1`、`group: hello`；新回归 5/5 × 3 模式全过。

## 写点分类（6.5 审计结论）

| 写点 | 分类 | 处置 |
|---|---|---|
| zlib `_publish`（unused_data，3 处调用） | 发布后覆写 | **接 `gc_wb_store`** |
| zlib `_set_tail`（unconsumed_tail，2 处） | 发布后覆写 | **接 `gc_wb_store`** |
| zlib `eof`（:93/220/306） | bool 标量 | 无需屏障 |
| re `_pattern_init`（pattern/groupindex） | 发布后覆写（二次 init） | **接 `gc_wb_store`**（防御性：Koala 侧禁止显式调 `__init__`，该路径当前不可从源码触发） |
| excobj | malloc 且无 GC 引用 | 无写点 |
| funcobj | code/cfunc 为 perm | 无需改造 |
| str/bytes/tuple/slice/range | 仅构造期写入 | §3.3 新对象即黑豁免 |
| fs.File / fs.Path / os.Process / os.Raw* | 引用字段仅构造期写入 | 同上 |
| typeobj 各槽 | perm→perm | 无需改造 |
| TaskObject.result | 已 `gc_wb_store_one`（步骤 3 B1-R） | 已完成 |
| TaskObject.fn/args | STW-1 快照根 | 无需屏障 |
| modobj.values / DbgCbRoot.fn | perm/root，STW-1 已 `_mark` 快照 | 无需屏障（见下） |
| zlib.Compress / binary.BinWriter / ByteOrder / fs.Stat / collections.BitSet / co.Mutex | 字段皆标量或裸 C 存储 | 无 GC 引用 |

**根/perm 写点的正确性论证（A3 措辞更正）**：根在 STW-1 已被 `_mark` 遍历，
被覆写的旧值本轮必已标记；新值按 §3.2 定理必为「快照可达」或「黑色新对象」。
故根写入无需屏障即正确，设计原文「对其写入永远走屏障」是**充分而非必要**
条件（保守接入亦正确）。现状 modobj.values / DbgCbRoot.fn 为普通存储，6.5
审计确认无需改造。

## R6 运行时结构复核

- **「channel 缓冲」「timer 堆」本仓不存在**：全量 grep 后「channel」仅指 GC
  栈扫描通道（gc.c 的 ks 通道），无缓冲队列结构；timer 堆亦无。R6 该两项记 **N/A**。
- 其余持 TValue 的结构已逐一核对（见上表），无遗漏的运行时结构。
- 静态 native 类型的追踪前提已写入设计 §8.5/§10.4：**`kl_reg_type` 注册且持
  GC 引用者必须自带 `_mark`**。

## 验收

| 门 | 结果 |
|---|---|
| debug gate（test-debug.sh） | lit **741 passed / 0 failed / 1 unsupported**；C 18/18 |
| release gate（test-release.sh） | lit **741 / 0 / 1**；C 18/18 |
| asan gate（test-asan.sh，detect_leaks=1） | lit **741 / 0 / 1**；C 17/17 |
| 新回归 `test_gc_native_fields.kl` | 5 用例 × 3 RUN（default/cms@512K·4P/stw@512K·4P）全过 |
| koala 库自测（wombat test koala） | **118 passed / 0 failed**，29 包（含 re/zlib/binary/socket） |
| 最小复现 | 修复前 rc=134 断言失败 → 修复后 rc=0 |

**release 首跑一次 FAIL 的定位（非缺陷）**：`test-ir/test_escape.kl` 报
`no check strings found with prefix 'CHECK:'`。该文件为未跟踪文件，mtime
19:50:44 恰落在 release lit 运行窗口内（结束 19:50:48），filecheck 读到了
外部进程尚未写完的文件；debug 跑（结束 19:50:11）早于该次写入故通过。
重跑 release lit → **741/0/1**，与 debug/asan 一致；且安装版与新 release 版
`koalac --dump=escape` 输出逐字相同，确认与本轮改动无关。

## 遗留

- 6.2 hashset 粒度问题仍待用户决策（暂缓）；6.3 collections / 6.4 linkedlist 未做。
- `build-std-koala-examples.sh` 用**安装版**工具链（`build-debug.sh` 的 install
  目标被注释），故 std 门禁不会跑到本地运行时改动；本轮改动全在 libs native
  的 `.so`，用 `wombat build koala` 重建后即可被三套 lit 门禁加载，不受此约束。
- socket 四类型的 `_mark` 由代码审计 + 库自测覆盖（其构造路径需 DNS/网络，
  未放入 lit 回归以免不稳定）。