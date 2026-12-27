# gh-167. de-ssa phi coalescing 在 local 声明处插入 class store 致 use-before-def（readline -O2 崩溃）

← 返回 [问题列表](../issues.summary.md)

- [x] 修复①（2026-12-27）：`_store_local_class` 遍历 local 的 `def_list`，在每个定义指令后补 `move lc, src`；verify abort 消除
- [x] 修复②（2026-12-27）：`_phi_optional_clash` 守卫拒绝「PHI 归并会让块内读点丢掉 optional」的合并（gh-163 的 `_optional_mismatch` 只覆盖非 PHI 成员，PHI 成员走 `replace_all_uses_with` 直接换掉读点）
- [x] 遗留（已定位并修复）：readline 包 `-O2` 误编译根因即修复②；`-O2` 重建 readline 后 `rl_mem.kl` no-jit 30/30、JIT 30/30 通过（`R=ab`）
- [x] 回归：新增 `test/test-run/test_phi_coalesce_optional_phi.kl`（默认 / `-O2` 双 RUN）+ `test_phi_coalesce_local.kl` + `test_ssa_optional_coalesce.kl`；`./test-debug.sh` 全量 lit 763/764（1 unsupported）+ ctest 18/18 绿
- [x] 遗留（已修，2026-12-27）：`int? != int?` cgen.c:951 崩溃——前端对 optional 变量互比干净报错（nil 字面量比较全部支持）+ slot 兜底 `_default___eq__/__ne__` 双 nil 判相等（泛型路径）；用例 `test_optional_ne.kl` / `test_optional_nil_compare.kl` / `test_generic_nil_eq.kl`，全量 lit 777/780（3 unsupported，0 失败）
- [x] 规则（2026-12-27）：本单收口期间新发现的问题一律追加到本页「遗留」块，不单独新建 issue（[gh-168](../issue-gh-168.md) float `%` 分裂是先行单独登记项）

### 详细描述

---

<details>
<summary>📋 现象</summary>

`-O2` 编译 `koala/readline` 包时 SSA verifier abort（gh-166 逐包扫描发现）：

```
[verify] @_move_row bb-1(while-body): mov %lc.cur_left.phi.1, %<unnamed> reads %<unnamed> before its definition
[verify] 1 error(s) after ssa-opt exit
```

`--no-inline` 同样复现（与内联无关）；`-O1` 正常。最小复现（`koalac repro.kl --ssa` 同样报错）：

```koala
func f(rows list[tuple[int, int, int]], pos int) int {
    var cr = rows.len() - 1
    var cc = 0
    var cur_left = 0
    var i = 0
    while i < rows.len() {
        let (start, end, left) = rows[i]
        if pos >= start && pos <= end {
            cr = i
            cur_left = left
            cc = cur_left + 1
            break
        }
        i += 1
    }
    return cr + cc + cur_left
}
func main() {}
```

</details>

---

<details>
<summary>🔍 根因</summary>

`phi_coalescing.c` PHASE A1 对非 phi 成员「在定义指令后插入 `move lc, val`」。当成员是
immutable local（`%left = local`，tuple 解构 let）时，**声明不是定义点**——真正的定义是
后面的 `move %left, %8`（RHS 求值之后）。A1 在声明处插入读未初始化 local 的 move；
PHASE B 把原 storing move retarget 到 lc 后，清理传播把 A1 move 的 src 换成 `%8`，
落在 `%8 = seq.get` 定义之前 → use-before-def。

dump 实证：licm 后 IR 正确（`%8 = seq.get` 在 `move %left, %8` 之前，phi 在 while-end），
de-ssa 后 `move %lc.cur_left.phi.1, %8` 出现在 `%8 = seq.get` 之前。

补充事实（本轮核实）：

- local 的写入（storing move 的 dst）登记在 `def_list` 上，`use_list` 只有读取；
- PHASE B 只遍历 `use_list`，**不会**把 storing move 的 dst retarget 到 `lc`
  （`src == val && dst == lc` 保护只针对 A1 插入的 move）；
- 因此「optionality 匹配时靠 PHASE B retarget storing move 即可」不成立：不补 move 的话
  `%left` 失去全部读者，`move %left, %7` 连同 `%7 = seq.get` 被 copy-prop + DCE 删除，
  class local 从未被赋值 → `-O2` 运行值错误（bb6 读未存储的 `lc.cur_left`）。

</details>

---

<details>
<summary>🔁 遗留问题最小复现</summary>

```koala
import "koala/readline"

func main() {
    let term = readline.MemoryTerminal("ab\r")
    let editor = readline.Editor(term)
    editor.set_input_area(1, 1, 80, 3)
    let s = editor.readline("> ")
    print("R=" + s!)
}
```

- 默认选项构建的 readline：`R=ab`，退出 0（0/6 失败）
- `-O2` 构建的 readline：SIGSEGV（30/30 必现）；`koala --test test_area.kl`、`test_editor.kl` 各 5/5 崩
- `-O2 --no-inline` 构建：交互式 lit 测试（`test-run/test_readline_exit_seq.kl`）输出异常
  （`hi` 回显后无 `got: hi`）

复现命令（`libs/koala/__ws__.toml` 加 `options = ["-O2"]`、`packages = ["readline"]`）：

```
wombat build koala --force      # 只重建 readline（-O2），写入 dist
koala /tmp/rl_mem.kl            # SIGSEGV
```

注意：`env.sh` 用 `$(pwd)` 拼 `KOALA_PATH`，必须在仓库根或 `libs/` **之外**的固定位置
source（`cd libs && source ../env.sh` 会让 `KOALA_PATH` 指向 `libs/libs/koala/dist`
而加载到旧的默认 readline，造成「有时通过」的假象）。

</details>

<details>
<summary>🔁 遗留缺陷最小复现（纯 koala，无 readline，修复②）</summary>

```koala
class Key {
    var name = "none"
    pub func __init__(name str) {
        self.name = name
    }
}

func next_key(n int) Key {
    if n >= 3 { return Key("eof") }
    return Key("a")
}

func search(n int) Key {
    return Key("s")
}

func f() int {
    var waiting Key? = nil
    var cnt = 0
    while true {
        var key = Key("none")
        if let k = waiting {
            key = k
            waiting = nil
        } else {
            key = next_key(cnt)
        }
        cnt = cnt + 1
        let name = key.name
        if name == "eof" { return cnt }
        if cnt == 1 {
            waiting = search(cnt)
            continue
        }
        if cnt == 2 {
            continue
        }
        print(name)
    }
    return 0
}

print(f())
```

- 修复前 `-O2`：`--no-jit` 触发 `to_obj` 断言（`object.h:316`，`tag > 65`），JIT 路径 SIGSEGV；
  `-O1` 正常（`a` / `4`）
- 修复后 `-O2`：`a` / `4`，de-ssa 里 `cmpne %lc.waiting.phi.0 Key?, nil`
- 关键 shape：`if cnt == 2 { continue }` 这条回边**不写** `waiting`，循环头 PHI 因此多一个
  join PHI（`%waiting.phi.2`）作操作数，两个类才会相遇；de-ssa 前 `cmpne` 读到的是非
  optional 的 `%lc.key.phi.0`

</details>

### 修复方案

---

<details>
<summary>🔧 已实施（phi_coalescing.c）</summary>

A1 对 local 成员改走 `_store_local_class`：遍历 `local->def_list`（而不是 `use_list`），
在每个定义指令之后插入 `move lc, src`：

- optionality 匹配：`src` 取定义指令的赋值源（同类型时），local 无其他读者，
  DCE 连 local 带其 storing move 一起清掉；de-ssa dump 只剩
  `%7 = seq.get ...` + `move %lc.cur_left.phi.0, %7`；
- optional mismatch（gh-163）：保持原行为（`src` 取 move 的赋值源，读点仍读 local），
  `test_ssa_optional_coalesce.kl` 锁定不变；
- 赋值源与 local 类型不同（数值窄化，如 `let v int64 = int8(..)`）：`src` 取 local 本身。

</details>

---

<details>
<summary>✅ 已验证</summary>

- 最小复现 `koalac --ssa` 不再 abort；
- `test/test-run/test_phi_coalesce_local.kl`：O1、O2 均 42/21/63/2；
- 新增 `test/test-run/test_phi_coalesce_optional_phi.kl`（默认 / `-O2` 双 RUN，`a` + `4`）通过；
  同 shape 的 `min6` 修复前 `-O2` 断言 `to_obj`、`-O1` 正常，修复后 `-O1`/`-O2` 都是 `a`/`4`；
- `test_ssa_optional_coalesce.kl`（gh-163 dump 形状）保持通过（move 序列未变，新守卫没误伤 dial 形状）；
- readline 用 `-O2` 重建 dist（`wombat build --force`）后：`koala --no-jit -O2 rl_mem.kl` 30/30、
  JIT 30/30 全通过，输出 `R=ab`（修复前 30/30 崩）；
- 改编译器后 wombat 仍判 dist「Up to date」不会自动重建（gh-165 已记同一机制），验证前必须 `--force`；
- `./test-debug.sh` 全量：lit 763/764（1 unsupported，0 fail）+ ctest 18/18 绿；
- lit 全量相关用例通过（前提：dist 的 readline 用默认选项重建——`-O2` 构建会污染 lit 测试用的 readline）；
- readline `--test` 各文件在默认构建的 dist 下通过（5/5）。

</details>

---

<details>
<summary>🔧 遗留已定位修复（PHI 归并丢掉 optional）</summary>

现象：`-O2` 构建的 readline，`rl_mem.kl` 必崩（`--no-jit` 是 `to_obj` 断言
`((v)->tag > (64 + 1))`，JIT 路径 SIGSEGV；崩点都在 `_edit` 的 `get_field`）。

根因链（每环已实测）：

1. SSA 正确：`%3 = cmpne %waiting.phi.0 koala/readline._Key?, nil`
2. coalescing 把 `%waiting.phi.0`（`_Key?`，单例类）并进 `%key.phi.0` 的类，leader 是
   `%key.phi.0`（`_Key`，非 optional）
3. PHASE B 对 **PHI 成员**直接 `replace_all_uses_with(lc, val)`（`phi_coalescing.c` 约 :1220），
   绕过 gh-163 的 `_optional_mismatch` 守卫（那只在非 PHI 分支）→ de-ssa 出来的是
   `%3 = cmpne %lc.key.phi.0 koala/readline._Key, nil`
4. isel 按操作数声明类型选规则：`find_binary_rule(OP_BINARY_NE, _Key)` 返回 NULL
   （`isel.c:121-143`），落到 `isel_lower_num_ops` 的 `OP_NUM_NE`
5. 运行时 `kl_call_ne(nil, nil)` → `kl_call_slot(SLOT_NE)` → `kl_get_native` 给所有类型兜底的
   `_default___ne__`（`!_same_object`，nil 不是对象）→ 返回 **true**，`if let` 走了错分支，
   后面的 `get_field` 读到 `tag=0` 的寄存器

为什么守卫必须加在「合并判定」（gh-163 曾以「会多出 move」否决合并期类型守卫）：非 PHI 成员的
`_optional_mismatch` 只是跳过单个 `set_operand`，原 SSA 值仍有定义寄存器可读，所以不增 move；
PHI 没有自己的定义，改名等于「删 PHI、使用者读类 local」，若只跳过该使用点，那个使用点读的值
就没有定义了。所以只能在合并阶段拒绝，代价是该 shape 下多一条边复制
（readline/最小复现里是 `move lc.key.phi.0, lc.waiting.phi.0`，排在
`move lc.waiting.phi.1, nil` 之前），换来判 nil 走正确的 optional 规则。

触发条件（缺一不可）：

- 被改名的 PHI 是 optional，且**有块内真实读点**（只当 PHI 操作数的是边绑定，随 PHI 一起消失，可安全改名）
- 合并后类 leader（即类 local 的类型）把 optional 丢掉了

为什么 readline 触发、`min5` 不触发：看循环头 PHI 是否以 join PHI（`%waiting.phi.2`）为操作数。
readline 的循环头被多个 `continue` 回边直接跳入，header PHI 带 `%waiting.phi.2` → `%waiting.phi.2`
先并入 header 类，`%waiting.phi.0` 保持单例 → 单例 `%key.phi.0` 才能和它合并；`min5` 的 header PHI
只有 `nil, %9`，`%waiting.phi.0` 先把 `%waiting.phi.2` 并入自己类，而 `%waiting.phi.2` 与
`%key.phi.0` 同块双 PHI → 干涉 → 拒绝合并。最小复现因此需要一个「不写 `waiting` 的 `continue`」。

修复（`src/klr/ssa/phi_coalescing.c`）：

- 新增 `_phi_used_normally(val)`：`use_foreach` 看是否还有非 `OP_IR_PHI` 的使用点；
- 新增 `_phi_optional_clash(cls_dst, cls_src)`：拿 leader 的 `ts` 与两个类里每个 PHI 成员的 `ts`
  比 optional 一致性，不一致且该 PHI 有块内读点则判冲突；
- `_try_merge` 在 `_elect_leader` 之后、`_check_interference` 之前调用它，冲突直接拒绝合并。

</details>

---

<details>
<summary>🔧 已修（前端 + slot 兜底）：optional 变量互比报错 / nil 常量比较支持 / 泛型 nil-nil 相等</summary>

**现象（修复前）**：两个 optional 直接比较时 `koalac` 在 cgen 断言退出（默认选项即复现，与本单修复无关）：

```
cgen.c:951: Why goes here?
koala: 'koalac' killed by signal 6
```

**最小复现**：

```koala
func f(a int?, b int?) bool {
    return a != b
}

func main() {
    var x int? = nil
    var y int? = nil
    print(f(x, y))
}
```

对照：`var x int? = 3; print(x != nil)` 正常输出 `true`（有 nil 字面量可走判 nil 规则）。

**崩溃根因链（已查清）**：

1. parser `parse_binary`（parser_expr.c:4738）双 optional 分支「兼容即放行」，只置 bool、不做 nil 分解；
2. irgen `emit_ir_binary` 原样发 `cmpne %a int64?, %b int64?`（操作数仍是 optional）；
3. isel `optional_rules` 对 reg-reg 选 `OP_REF_NE` / `OP_REF_EQ`；
4. `lower_operands` 的 `is_binary` 不覆盖 `OP_REF_NE`，落 `default: break`，参数操作数未展平；
5. cgen `get_mach_oper` 取到 `RAW_OPER_NONE` → `default: UNREACHABLE()`（cgen.c:951）abort。

触发形状是「参数」：`func f(a int?, b int?)` 的 `a != b`（自比 `a != a`、`==` 同样崩）；main 里
常量/nil 初始化的 local 会被 const-copy-prop 转发成常量比较（`cmpne 1,2` / `cmpne nil,nil`）而幸免。

**决定（2026-12-27，二次修订）**：按「**变量还是 nil 常量**」区分——
一侧是 **nil 字面量**（`x == nil` / `nil != x` / `nil == nil` / `nil != nil`）**全部支持**；
两个 **optional 变量**互比（`a == b`，含自比 `a != a`）在 parser 干净报错。
这是**前端 bug**（放行后后端崩溃），不在后端/运行时补规则。
第一版文案 `cannot compare two optional types ...` 被指出范围表述过宽（并非 optional 不能比较），
已改为：`cannot compare two optional variables with '%s' operator; only comparison with 'nil'
is allowed, unwrap them first.`

**修复（已落地，仅 parser）**：`src/parser/parser_expr.c` `parse_binary` 双 optional 分支，
放过「与 nil 字面量比」后其余一律 `kl_error`（上述新文案）。用例：`test/test-kl/test_optional_ne.kl`
（报错对照，含自比）；`test/test-kl/test_func.kl` 的 `opt == opt` / `opt != opt` CHECK-NEXT 同步新文案。

**两条路径的区分**：源码层 nil 字面量比较走 isel 的 `OP_REF_EQ_NULL` / `OP_REF_NE_NULL`
（判 nil 快路径），一直正确（`nil != nil` → false）。运行用例：
`test/test-run/test_optional_nil_compare.kl`（10 种字面量形状 + 4 个 if 条件，-O1 / -O2 / no-JIT 三 RUN）。

**泛型 slot 兜底 nil-nil（新发现，已修，方向 A 用户授权）**：
此前「正常源码到不了 slot 兜底的 nil-nil 形状」的论断**有误**：泛型内 `T == T` 在实例化前
不是 optional，前端双 optional 拦截不生效，实例化为 `int?` 后走 slot 兜底
`_default___eq__` / `_default___ne__`（`_same_object` 只比对象指针，nil 不是对象）。最小复现（修复前输出）：

```koala
func eq[T](a T, b T) bool { return a == b }
func ne[T](a T, b T) bool { return a != b }

func main() {
    var x int? = nil
    var y int? = nil
    print(eq(x, y))   // false，应为 true
    print(ne(x, y))   // true，应为 false
    print(eq[int?](nil, nil))   // false，应为 true
    print(ne[int?](nil, nil))   // true，应为 false
}
```

修复前 JIT / no-JIT 一致错；非 nil 值比较（`eq(z,w)`，z=w=3）本来就按值走，正确。

**修复（方向 A，2026-12-27）**：`src/runtime/native_libs.c` 的 `_default___eq__` / `_default___ne__`
在 return 前加 `is_nil(self) && is_nil(args)` 判断：双 nil → eq true / ne false；
单侧 nil 仍由 `_same_object` 判不等（nil 非对象），行为不变。用例：
`test/test-run/test_generic_nil_eq.kl`（nil-nil / nil-值 / 值-值 × eq/ne，三 RUN），修复后全对。

**验证插曲**：改完重建后首跑仍旧错——`LD_LIBRARY_PATH` 把 `~/.local/lib`（已安装旧库）排在
二进制 RUNPATH 之前，`install-debug.sh` 后即正确（gh-165 同类陈旧产物问题，非代码路径问题）。

</details>

---

<details>
<summary>🔗 关联</summary>

- [gh-166](issue-gh-166.md)：逐包 `-O2` 扫描发现（readline 包）。
- [gh-161](issue-gh-161.md) / [gh-163](issue-gh-163.md)：同文件既有修复（CFG 干涉 / optional mismatch）；
  gh-163 的 `_optional_mismatch` 只覆盖非 PHI 成员，PHI 成员（`replace_all_uses_with`）由本单
  `_phi_optional_clash` 在合并阶段拦住。
- [gh-165](issue-gh-165.md)：陈旧 dist 机制（wombat 不随编译器变化重建，需 `wombat build --force`）。

</details>