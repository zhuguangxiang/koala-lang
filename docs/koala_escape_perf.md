# Koala 逃逸分析性能对比

记录逃逸分析（[gh-157](../issues/issue-gh-157.md)）各基准在开 / 关 `--enable-escape` 下的性能对比与机理分析，供步骤 2/3/4/4a/5 的收益评估与回归参照。对应 gh-157 步骤 4b。

> 结论速览：**逃逸分析的收益集中在「大量短命、不逃逸对象」的负载**；容器扩容 / 标量存储吞吐型负载（如 `alloc_list`）几乎无收益。native 逃逸摘要（步骤 4a）落地前，凡对象经 native 调用一律判逃逸，真实基准普遍零收益。

---

## 测试方法

- **工具**：`hyperfine -w 3 -r 10`（预热 3 轮 + 测 10 轮），debug 构建，JIT 默认开启。
- **对比项**：同一基准 `koala <file>.kl`（关 escape）vs `koala <file>.kl ++ --enable-escape`（开 escape）。
- **环境**（koala 驱动经 `posix_spawnp("koalac")` 按 PATH 找编译器，`env.sh` 不改 PATH，必须手动置顶，否则调到安装版旧 koalac）：

```sh
export PATH=build/debug/bin:$PATH
export LD_LIBRARY_PATH=build/debug/lib:test/test_pkg
export KOALA_PATH=libs/std/dist/:libs/koala/dist/:test/:./
hyperfine -w 3 -r 10 \
  'build/debug/bin/koala bench/alloc_escape.kl' \
  'build/debug/bin/koala bench/alloc_escape.kl ++ --enable-escape'
```

- **判定核对**：`koalac <file>.kl --ssa --enable-escape --dump=escape` 打印各分配点 `no-escape` / `escapes`。
- 数值为单次会话实测（2026-12-24），不同机器 / 构建会有差异，趋势与量级为准。

---

## 结果汇总

| 基准 | 关 escape | 开 escape | 加速比 | 分配点判定 | 收益来源 / 状态 |
|---|---|---|---|---|---|
| `bench/alloc_escape.kl` | 227.2 ± 1.6 ms | 227.4 ± 3.7 ms | **1.00 ± 0.02×** | Point `escapes` | 4a 未做，native 闸门；**4a 后预期大幅提速** |
| `bench/alloc_list.kl` | 108.8 ± 3.7 ms | 107.6 ± 2.4 ms | **1.01 ± 0.04×** | list `escapes` | 容器吞吐型，**4a 后仍 ≈0** |
| `bench/alloc_sroa.kl` | 103.7 ± 3.5 ms | 13.5 ± 1.4 ms | **7.71 ± 0.84×** | Point `no-escape` | SROA（步骤 2，已实现） |

---

## 各基准详解

### 1. `bench/alloc_escape.kl` —— 专测逃逸分析（主基准）

每轮新建短命 Point、写两字段、仅传只读 native `str`→`len` 后丢弃，语义上不逃逸（Point 实现 `ToString`，`to_str` 返回常量串）：

```koala
class Point : ToString {
    var x int
    var y int
    func to_str() str { return "Point" }
}
func main() {
    var sum = 0
    for i in range(0, 2000000) {
        let p = Point()
        p.x = i
        p.y = i + 1
        sum += len(str(p))
    }
    print(sum)   // 10000000
}
```

- **现状（4a 未做）**：`escape.c::resolve_callee` 对 native 返回 NULL → `str(p)`/`len` 实参一律判 GLOBAL → Point `escapes`，SROA 无从下手。开 / 关 escape **1.00 ± 0.02×**（零差异）。
- **4a 落地后**：只读 native（`str/len/print/hash/==/contains`）标 `@noescape` → Point 保持 NONE → SROA 拆成寄存器、删每轮分配 → 预期大幅提速（量级参照 `alloc_sroa.kl` 的 7.71×）。
- 这是衡量**步骤 4a** 收益的主基准。

### 2. `bench/alloc_list.kl` —— 容器吞吐参照（非逃逸敏感）

单个 list append 2M int 标量 + 动态下标求和：

```koala
func main() {
    let l = list[int]()
    for i in range(0, 2000000) { l.append(i) }
    var sum = 0
    for i in range(0, l.len()) { sum += l[i] }
    print(sum)   // 1999999000000
}
```

- 只有两个分配点且都 `escapes`：`%0 (new)` 是 list、`%14 (build_tuple)` 是 print 实参元组，**无 NONE 点**。
- 2M 次 append 的是 **int 标量**，内联存进 list 的 TValue 数组，**无逐元素堆分配**；主要成本是数组几何扩容 + 标量存储 + 下标求和，逃逸分析碰不到。
- list 经**存储型** native `append` 逃逸（`append/insert/map[k]=v` 永不标 noescape），且动态下标 2M 元素本就不能 SROA / 栈分配 → **4a 后仍 ≈0**。
- 用作对照：说明逃逸分析不改善容器扩容 / 标量存储吞吐，**不是衡量逃逸收益的合适基准**。

### 3. `bench/alloc_sroa.kl` —— SROA 标量替换探针

与 `alloc_escape` 唯一差别：**不经任何 native**，纯局部读写字段：

```koala
class Point {
    var x int
    var y int
}
func main() {
    var sum = 0
    for i in range(0, 2000000) {
        let p = Point()
        p.x = i
        p.y = i + 1
        sum += p.x * p.x + p.y * p.y
    }
    print(sum)   // 5333333333334000000
}
```

- Point 判 `no-escape` → **SROA（步骤 2，已实现）** 拆成寄存器、删每轮分配 → **7.71 ± 0.84×**（103.7→13.5 ms），省掉 2M 次堆分配与 GC 压力。
- 证明：纯局部读写无需 4a 即可获益；`alloc_escape` 与它的差距正是「只读 native 闸门」的代价，即 4a 要消除的部分。
- 注意 class 体须**多行**：单行 `class Point { var x int; var y int }` 触发 [gh-158](../issues/issue-gh-158.md) parser SIGSEGV（koala 驱动默认旗标路径）。

---

## 机理与现状

- **native 闸门**：`src/parser/opt/escape.c::resolve_callee` 对无 Koala 函数体的 `@native`/`@intrinsic` 返回 NULL，`OP_CALL` 把全部实参升 GLOBAL。保守正确，但只读 native（`len/print/str/hash/==`）也令短命对象判逃逸。**步骤 4a** 给只读 native 标 `@noescape` 开这道闸。
- **SROA 适用面**：NONE 且仅经不可变局部槽按常量标量字段读写的对象（步骤 2/2b 已实现）。对象整体传入任何调用（含 noescape native）一律不做 SROA（拆散后无法整体传参；唯一例外是 class 的 trivial `__init__`，会被折叠删除）。**NONE ≠ 可 SROA**：标 `@noesc` 只改 verdict，不删整体传 call 的分配。精确规则见 [koala_escape_rules.md](koala_escape_rules.md)。故 `alloc_escape` 的收益路径是 4a 让 Point 保持 NONE 后再 SROA。
- **栈分配（步骤 3）**：救 SROA 拆不掉的 NONE 对象（引用字段 / phi / 多槽 / 整体传 noescape native）；含协程挂起点的函数不做。

| 步骤 | 状态 | 对本组基准的影响 |
|---|---|---|
| 0 接入流水线 / 1 验证 / 2 SROA / 2b 元组 SROA | ✅ 已实现 | `alloc_sroa.kl` 7.71× |
| 4a native 逃逸摘要 | ⏳ 待做 | `alloc_escape` 由 1.00× → 预期大幅提速 |
| 3 栈分配 / 5 JIT 屏障消除 | ⏳ 待做 | 进一步扩大收益面 |

---

## 待补（后续步骤落地后追加）

- [ ] 4a 落地后：`alloc_escape` 开 / 关 escape 实测（预期 Point 判 NONE、大幅提速）。
- [ ] 3 栈分配落地后：引用字段 / phi / 多槽对象基准。
- [ ] GC 分配计数对比（开 / 关 escape 的堆分配次数与 GC 耗时）。

---

## 变更记录

- 2026-12-24：建档，记录 `alloc_escape` / `alloc_list` / `alloc_sroa` 三组实测（步骤 2/2b 已实现、4a 未做）；`alloc_sroa.kl` 入库为正式基准。