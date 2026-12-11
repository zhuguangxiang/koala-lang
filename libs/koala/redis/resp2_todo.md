# RESP2 协议完整性 TODO

> 基于对 `protocol.kl`、`reply.kl`、`result.kl`、`conn.kl` 与 `std/io`
> （`read_line` / `read_exact`）实现的逐条对照（2026-12）。
> 现状：5 种回复类型的常规编解码已完成，43 个协议测试通过；
> 剩余差距分为规范偏差、防御缺失、错误语义、通信模式四类。

## 一、偏离规范（正确性）

- [x] **P1 二进制安全的 Bulk String**（2026-12 完成，取兼容方案）
  - `BulkReply` 保留 `value str`（有损 UTF-8 解码），新增 `raw bytes` 精确字节；
    `BulkReply.from_bytes(raw)` 由解码器使用。
  - 配套已落地：`encode_bytes(id, list[bytes])`；`Command` 内部存 bytes，
    新增 `arg_bytes` / `extend_bytes` / `args_bytes`（`args()` 仍返回 str，兼容）；
    client 新增 `get_bytes` / `set_bytes`；`Conn.write_cmd` 走 `encode_bytes`。
- [x] **P2 错误作为数组元素**（2026-12 完成）
  - 新增 `ErrorReply(code, msg) : Reply`，数组解码原样保留错误元素；
    顶层错误仍转换为 `Result.error`。`Transaction.exec` 将 ErrorReply 元素
    映射为该命令自己的失败 Result（经 `error_result(msg)` 分类），
    EXEC 单条命令错误可独立定位，原"共享错误"限制已消除。
- [x] **P3 Null 长度严格校验**（2026-12 完成）
  - 仅 `-1` 合法，其余负数返回 `ERR_PROTOCOL`（`$-2` / `*-3` 有测试）。
- [x] **P4 行尾严格校验**（2026-12 完成）
  - `decode` 改用 `read_until(line, '\n')` 并校验末字节为 `\r`，
    缺 `\r` 返回 `ERR_PROTOCOL`（不再使用宽容的 `read_line`）。
- [x] **P5 整数解析边界**（2026-12 完成）
  - 新增 `_parse_int`：可选 `-` + 纯数字，拒绝 `+5`、空格、空串、尾部杂字符；
    去前导零后按位数/字典序做 int64 范围检查（`to_int_or` 本身拒绝溢出，
    但接受 `+5`/空格，故需手动格式校验）。边界值与溢出均有测试。

## 二、防御性缺失（健壮性 / 安全）

- [x] **D1 bulk 长度上限**（2026-12 完成）
  - 新增 `Limits.max_bulk_len`（默认 512MB = 536870912，对齐 Redis
    `proto-max-bulk-len`）；`$N` 超限在分配/读取载荷前返回 `ERR_PROTOCOL`。
  - 经 `Options.max_bulk_len` 配置，`Conn.setup` 应用（握手回复同样受限）。
- [x] **D2 数组长度上限**（2026-12 完成）
  - `Limits.max_array_len`（默认 1000000 元素）；`*N` 超限返回 `ERR_PROTOCOL`。
  - 经 `Options.max_array_len` 配置。
- [x] **D3 嵌套深度上限**（2026-12 完成）
  - `Limits.max_depth`（默认 64 层，顶层帧为第 0 层）；`decode` 内部改为
    `_decode(br, limits, depth, line)` 递归，超深返回 `ERR_PROTOCOL`。
  - 经 `Options.max_depth` 配置。超限即 `ERR_PROTOCOL` → Conn 标记 broken →
    池丢弃重连，不会读到错位流。
- [x] **D4 读取效率**（2026-12 完成）
  - 类型字节改用 `avail()/fill()` 探测 + `peek(1)` + `discard(1)`，
    不再每帧分配 `bytes(1)`（`peek` 数据不足会 panic，故先探测）。
  - 行缓冲整棵回复树复用一个 `Buffer`（每帧入口 `clear()`；头部在递归前
    已转 str，复用安全）。

### 审查修复（2026-12，D 段完成后复审）

- [x] **R1 头部行长度上限**：`read_until` 原本不限长，恶意 endless `+`/`-`/
  长度行可耗尽内存。新增 `Limits.max_line_len` / `Options.max_line_len`
  （默认 64KB），`_read_line` 分块扫描、超限即 `ERR_PROTOCOL`；
  只限头部行，bulk 载荷仍由 `max_bulk_len` 管。
- [x] **R2 限额值校验**：≤0 的限额回退默认值（`Limits.sanitized()`），
  不再出现"上限为 0 拒绝一切"。
- [x] **R3 深度语义修正**：`max_depth` 明确为**数组嵌套层数**（顶层数组为
  第 1 层），检查移到数组分支；最深层数组内的标量不再被误拒。
- [x] **R4 EXEC 回复严格校验**：数组长度与命令数不符、或回复既非数组也非
  nil → `ERR_PROTOCOL` + `Conn.mark_broken()`（新增）→ 池丢弃；
  `*-1` 才视为 WATCH 中止。新增 `Conn.mark_broken()` 与
  `Transaction._fail_pending` 辅助。
- [x] **R6 简单字符串裸 CR**：`+`/`-` 行内含 `\r` → `ERR_PROTOCOL`（RESP 规范）。
- R5（单回复总量预算）与 R7（bulk 按声明长度一次性分配，与 Redis 自身一致）：
  记录为已知限制，暂不改代码；限额按单帧计，见 `Limits` 文档。

### 第二轮审查修复（2026-12，R 段完成后复审）

- [x] **W1 WATCH 状态泄漏**（正确性）：watch 后未排队任何命令就 exec/discard
  时，原先既不发 MULTI 也不发 DISCARD，Conn 带着 WATCH 回池，可能让下一个
  事务莫名中止。新增 `Transaction._watched` 标记与 `_clear_watch`：收尾时
  若无排队命令则发 `UNWATCH`（新增 `CMD_UNWATCH`）；UNWATCH 失败 →
  `mark_broken()` → 池丢弃。文档说明 watch 后必须以 exec/discard 收尾。
- [x] **W2 测试端口冲突**：test_transaction.kl 改用 `listen("127.0.0.1:0")`
  + `local_addr().port()`，内核分配空闲端口，不再写死 16399。
- [x] **W3 每回复限额清洗开销**：`Limits.sanitized()` 成为公开方法；
  `Conn.setup` 清洗一次并缓存，`receive` 走内部 `decode_checked`，
  热路径不再每回复新建 2 个 Limits。公开 `decode` 行为不变。
- W4（`_integer` 的 -1 哨兵与合法 -1 混淆）：不改 API，文档提示用
  `execute()` 区分（TTL 永不过期、负数计数）。
- W5（SCAN 游标按 int64 解析）：实际游标受哈希表大小约束，仅文档说明。

### 第三轮审查修复（2026-12，W 段完成后复审）

- [x] **X1 execute() 拦截破坏请求/回复契约的命令**（正确性）：
  `SUBSCRIBE`/`PSUBSCRIBE`/`SSUBSCRIBE`/`MONITOR`（推送回复会被错配给后续
  命令）、`MULTI`/`EXEC`/`DISCARD`/`WATCH`/`UNWATCH`（绕开 Transaction 状态
  管理）、`CLIENT REPLY`（回复数错位）、`HELLO`/`RESET`/`QUIT` 在
  `Client.execute` 本地拒绝，返回新增的 `ERR_UNSUPPORTED`(19)，不触碰网络；
  命令名大小写不敏感。内部 Transaction/握手不受影响。`SELECT` 放行，
  文档提示重连后回到 `Options.db`。
- [x] **X2 Conn.close() 幂等**：fd 编号可能被新 socket 复用，二次 close 会
  误关他人连接。新增 `_closed` 守卫；close 同时置 `_broken`，关闭后的 Conn
  不会再被使用或回池。
- [x] **X3 脚本化测试静默跳过**：`_scripted` 搭建失败（listen/dial/accept）
  改为 `ut.assert(false, ...)` 直接判失败——只依赖回环 TCP，不允许跳过。
- X4（阻塞命令超时 ≥ read_timeout_ms 会断连重连）：`execute` 文档说明。

### 第四轮审查修复（2026-12，X 段完成后复审）

- [x] **Y1 拦截绕过**（正确性）：X1 只拦了 `Client.execute`，但
  `client.pipeline().add(...)` 与 `multi().add(...)` 同样是公开入口：
  Pipeline 里混入 SUBSCRIBE 仍会错位；MULTI 内 EXEC/RESET/QUIT 会被服务端
  立即执行而非排队，`add` 误判 +QUEUED。拦截逻辑提为包内共享的
  `unsupported_result(cmd)`（cmd.kl），`execute`/`Pipeline.add`/
  `Transaction.add` 三个入口统一检查；Transaction 在 acquire/发 MULTI 之前
  拒绝。内部事务控制命令直连 Conn，不受影响。
- [x] **Y2 事务未收尾的可用性陷阱**：Koala 无析构机制，放弃的 Transaction
  会永久占用单连接池。不改池语义；`multi()` 与 Transaction 文档明确
  "每条代码路径都必须以 exec/discard 收尾，提前返回先 discard"，
  并以测试确认 discard 可重复、任意状态调用安全。
- [x] **Y3 无参数形式的拦截测试**：MULTI/EXEC/MONITOR 不带参数的写法纳入
  Y1 测试。

### 第五轮审查修复（2026-12，Y 段完成后复审）

- [x] **Z1 拦截名单不全**（正确性）：RESP2 下 UNSUBSCRIBE/PUNSUBSCRIBE/
  SUNSUBSCRIBE 每个频道各回复一次（无订阅也回复），SYNC/PSYNC 会把 socket
  变成复制流——都会让回复错位。五个命令加入 `unsupported_result`，
  三个入口自动生效。
- [x] **Z2 hgetall 奇数长度回复**：奇数长度的平铺数组是坏回复，此前会静默
  丢掉最后一个元素；现在返回 nil。脚本化 socket 测试确认后续 PING 不受影响。
- [x] **Z3 zadd 分数精度丢失**：`str(float)` 用 `%.16g`，非往返安全
  （如 0.1+0.2 会被写成 0.3）。改用 `to_str_exact()`（15→17 位最短往返
  表示，见 floatobj.c `_float_to_buf_exact`）。live 测试：0.1+0.2、
  17 位有效数字、1e300、-0.0 的 zadd/zscore 精确往返。
- [x] **Z4 空列表处理不一致**：del/mget/hdel/hmget 空列表时本地直接失败
  （-1/nil），不再把参数不足的命令发给服务端，与 sadd_all/srem_all 一致。

### 第六轮审查修复（2026-12，Z 段完成后复审）

- [x] **A1 set_opts 负数 TTL 被静默丢弃**（正确性）：`if opts.ex > 0` 会把
  负数 EX/PX 悄悄丢掉，写入永不过期的 key 还返回 true。现在 ex/px < 0 本地
  直接返回 false，不发送；SetOptions 文档同步。
- [x] **A2 mset 空 dict**：Z4 的遗漏项，空 dict 本地返回 false，不发送。
- [x] **A3 hscan/zscan 奇数元素个数**：items 按 field/value（member/score）
  交替，奇数长度是坏回复，返回 nil（scan/sscan 不需要）。脚本化测试确认
  后续 PING 不受影响。
- [x] **A4 execute 文档过时**：拦截名单补上 UNSUBSCRIBE 系列与 SYNC/PSYNC，
  并注明完整名单在 `unsupported_result`。
- [x] **A5 TLS 默认行为核查**（仅文档）：koala/tls 默认校验证书（系统信任
  库，`skip_verify` 默认 false），SNI/证书主机名取自 dial 的 host，
  SingleTlsPool 默认安全。私有 CA / 自定义 server_name 暂不能通过
  redis.Options 配置——文档写明变通方法（系统级信任 CA，或自行用
  tls.TlsOptions 拨号后包装 Conn）。

### 第七轮审查修复（2026-12，A 段完成后复审）

本轮逐行读完剩余未细读面（pipeline 执行路径、conn 握手/读写、Command
构造、请求编码），未发现新的正确性问题；审查收敛。

- [x] **B1 Pipeline.add 文档过时**：拦截名单改为指向 `unsupported_result`，
  与 execute 一致，避免再次过时。
- [x] **B2 负数超时与越界端口**（健壮性）：原生 setsockopt 对负数 ms 会算出
  负 tv_usec 而 EINVAL，且返回值被丢弃——负数超时静默变成"无超时"。
  `Conn.setup` 现在把负数读/写超时钳为 0（与 dial 的 `>0` 语义一致），
  Options 文档注明。两个池的 acquire 在拨号前检查端口 1–65535，
  越界直接返回 nil。

## 三、错误回复语义

- [x] **E1 保留原始错误码单词**（2026-12 完成）
  - `Result` 新增 `errcode str`：服务器错误保存消息首单词（含未知前缀，
    如 `CROSSSLOT`），本地错误（IO/TIMEOUT/PROTOCOL/NOEXEC）与成功时为空。
  - 由 `_err_from_server` 统一填充，顶层错误与 `error_result`（EXEC 元素）
    两条路径一致。
- [x] **E2 扩充错误分类**（2026-12 完成，新增 ERR_* 8–18）
  - `WRONGPASS`(8) / `NOPERM`(9)（认证与权限）
  - `EXECABORT`(10)（事务）
  - `NOSCRIPT`(11)（EVALSHA 回退依赖）
  - `BUSY`(12) / `LOADING`(13) / `READONLY`(14) / `MASTERDOWN`(15) / `OOM`(16)
    （可重试 / 切节点）
  - `MOVED`(17) / `ASK`(18)（为 Cluster 预留）
  - 未知前缀仍归 `ERR_SERVER`，原始单词可经 `errcode` 分支。

## 四、通信模式（非请求-响应）

- [ ] **M1 Pub/Sub**
  - 现状：`Conn.receive()` 可解码推送帧，但 Pipeline/Client 均为
    "发 N 收 N"，无持续消息循环与专用连接。
  - 方案：新增 `PubSub` 类，独占一个 Conn；提供 `subscribe` / `psubscribe` /
    `unsubscribe` / `next_message(timeout)`；解析 `message` / `pmessage` /
    订阅确认三种推送。
- [ ] **M2 MONITOR**
  - 现状：不支持服务端持续推送 `+` 状态行。
  - 方案：复用 Pub/Sub 的持续接收机制。
- [ ] **M3 订阅状态机**
  - 现状：无。订阅态下仅允许 (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT / RESET。
  - 方案：PubSub 内维护订阅计数与状态，拒绝非法命令。
- [x] **M4 内联命令**：无需实现。客户端按规范发送 RESP 数组格式（现状正确）。

## 五、实施顺序

1. Reply 模型：`ErrorReply` + BulkReply 二进制方案（P1、P2，先定 API 避免返工）
2. `decode` 严格化与上限（P3、P4、D1–D3）
3. `encode_bytes` 与 Command bytes 参数（P1 配套）
4. 错误分类（E1、E2）
5. Pub/Sub / MONITOR / 状态机（M1–M3）
6. 整数边界与效率（P5、D4）

## 六、测试计划（追加到 test/test_protocol.kl 等）

- [x] 二进制 bulk 往返（含 `\x00`、非法 UTF-8 字节；离线 + 真实服务器 set_bytes/get_bytes）
- [x] `$-2` / `*-3` 被拒绝（ERR_PROTOCOL）
- [x] 超长 bulk / 超长数组 / 超深嵌套被拒绝（含边界值、nil 不受限、默认上限
  拒绝巨大声明长度；live：max_bulk_len/max_array_len 触发 ERR_PROTOCOL 后重连）
- [x] 超长头部行被拒绝（含边界、endless 无换行、长度行；行上限不影响 bulk 载荷）
- [x] 限额 ≤0 回退默认；max_depth 按数组层数（max_depth=1 边界）
- [x] `+`/`-` 行内裸 `\r` 被拒绝
- [x] EXEC 数组长度不符 / 非数组非 nil → ERR_PROTOCOL 且丢弃连接；`*-1` 为
  WATCH 中止（test_transaction.kl：脚本化 socket 对，无需真实服务器与并发）
- [x] watch-only exec/discard 发送 UNWATCH（peer 端逐字节校验 wire）；
  UNWATCH 失败丢弃连接；live：watch+discard 后同一 Conn 的新事务不受
  旧 watch 键改动影响（W1 回归）
- [x] execute() 本地拒绝破坏流契约的命令（ERR_UNSUPPORTED，不 acquire）；
  普通命令/CLIENT ID/SELECT 放行；live：拒绝后连接仍健康（X1）
- [x] Conn 双关闭安全（X2）；脚本化测试搭建失败直接判失败（X3）
- [x] Pipeline.add / Transaction.add 同样拦截（ERR_UNSUPPORTED，不入批、
  不 acquire、不发 MULTI）；live：pipeline 混入 SUBSCRIBE 后其余命令回复
  仍对齐（Y1）；discard 可重复调用（Y2）
- [x] UNSUBSCRIBE/PUNSUBSCRIBE/SUNSUBSCRIBE/SYNC/PSYNC 同样拦截；live：
  pipeline 混入 UNSUBSCRIBE 后 GET 回复仍对齐（Z1）；hgetall 奇数长度回复
  返回 nil（Z2）；zadd/zscore 高精度分数精确往返（Z3）；空列表本地失败、
  不占连接（Z4）
- [x] set_opts 负数 ex/px 本地失败（A1）；mset 空 dict 本地失败（A2）；
  hscan 奇数元素个数返回 nil、后续 PING 正常（A3）
- [x] 负数读/写超时按 0 处理、setup 后连接可用（B2）；越界端口 acquire
  直接返回 nil、不拨号（B2）
- [x] 数组中的错误元素被保留（ErrorReply；含 EXEC 单条命令错误的 live 测试）
- [x] 64 位整数边界与溢出行为
- [x] 行尾缺 `\r` 被拒绝
- [x] 各新增错误码的分类（离线全前缀覆盖 + live NOSCRIPT / EXECABORT / WRONGPASS）
- [ ] Pub/Sub 真实服务器测试（订阅确认、message、pmessage、退订）

## 七、生产级差距与补齐路线（2026-12，七轮审查收敛后评估）

**结论**：RESP2 协议层基本完整、可算生产质量（解码限额、协议严格性、
回复对齐、事务语义、二进制安全，194 测试 JIT/解释双模式全过）。
客户端整体目前只适合**单线程、单实例、非集群**场景；通用生产级还缺
以下能力，按影响排序：

- [ ] **P1 真正的连接池与并发支持**（最大缺口）：`SingleTcpPool` 仅一条
  连接且明确非线程安全；连接被占用时其他请求直接失败
  （"connection unavailable"）而非等待。需要：可配置连接数上限、
  acquire 可等待、空闲连接回收、与现有 `ConnPool` trait 兼容
  （pipeline/transaction 不感知实现）。
- [ ] **P2 断线重试与健康检查**：空闲连接被服务端 timeout/重启断开后，
  下一条命令必然失败、再下一条才重连。需要：借出前健康检查
  （或失败检测），幂等命令在连接级失败（ERR_IO/ERR_TIMEOUT）后
  自动重试一次；注意事务/pipeline 不可盲目重试。
- [ ] **P3 类型化方法的错误语义**：失败统一 -1/nil/false，而 -1 可能是
  合法值（TTL、INCRBY）。需要提供能区分错误原因的结果形态
  （或补充一组返回完整 Result 的 typed 变体），涉及 API 设计决策。
- [ ] **P4 TLS 配置项**：`Options` 无法配置私有 CA（ca_pem）、自定义
  server_name、客户端证书（mTLS）。默认校验已确认开启（A5），
  但云上 Redis 常需这些配置。
- [ ] **P5 每命令超时**：BLPOP 等阻塞命令必须在全局 read_timeout_ms 内
  完成，否则断连（X4 已记录）。需要 per-command 超时覆盖或
  阻塞命令专用路径。
- [ ] **P6 Cluster / Sentinel**：MOVED/ASK 目前当普通错误返回；
  无槽位路由、无主从发现/故障转移。按实际需求决定优先级。
- [ ] **P7 可观测性**：无日志、指标、慢命令钩子；线上排障困难。
- [ ] **P8 深度验证**：无 fuzz（随机字节喂解码器）、长稳测试、性能基准、
  真实故障注入（半开连接、慢速服务端、大回复压测）。

**最小生产级路线**：P1 → P2 → P3 → P4 → P8；P5/P6/P7 按需。
Pub/Sub 仍按既有决策暂不支持（见"四、通信模式"）。

**当前可用场景**：单线程脚本/工具/后台任务、单个 Redis 实例，
调用方接受"重连后第一条命令失败需自行重试"。

## 待决策

1. ~~`BulkReply` 直接改 `bytes` 还是新增 `raw` 字段？~~ 已定：兼容方案，
   `value str`（有损解码）+ `raw bytes`（精确字节）。若 2.0 允许破坏性变更可再收敛。
2. Pub/Sub / MONITOR 是否纳入本轮"完整 RESP2"范围？
   已定（2026-12）：暂不支持；破坏请求-响应契约的命令一律本地拦截
   （`unsupported_result`）。生产级差距见"七"。
3. ~~上限默认值与 `Options` 配置项命名。~~ 已定：`Options.max_bulk_len` /
   `max_array_len` / `max_depth`，默认 512MB / 1000000 / 64；独立 `Limits` 类
   承载解码限额，`decode(br, limits? = nil)` 可选传入。
4. 生产级补齐（见"七"）：是否启动 P1 连接池？并发模型（goroutine +
   通道/锁）与 P3 的 API 形态（破坏性变更 vs 新增 typed 变体）需要先定。

## 验证方式

在 `koala/redis` 目录下：

```bash
wombat build
wombat test
KOALA_JIT=0 wombat test
```