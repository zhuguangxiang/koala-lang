# 173. 跨模块断点不可用：`b <func>` / `b <file>:<line>` 只搜当前帧所在模块

→ [返回索引](../issues.summary.md)

- [x] `b <func>` 支持导入模块的函数（原报 `function not found`）
- [x] `b <file>:<line>` 支持导入模块的源文件（原报 `no line`）
- [x] 新增回归 test_debug_cross_module.kl（test_pkg/pkg_with 覆盖层）
- [x] docs/koala_debug.md 补充跨模块断点解析说明

---

### 详细描述

---

<details>
<summary>🔍 现象（手工验证 test_pkg/pkg_with）</summary>

主模块 `from "test_pkg/pkg_with" import make`，停在主模块帧时：

- `b make` → `function not found: 'make'`；
- `b __pkg_with__.kl:47` → `no line 47 in '__pkg_with__.kl'`；
- 先 `s` 步入包内函数、停在包模块帧后再设同样断点则成功。

跨模块的 `s`（步入）、`p name`（跨模块名表）、`bt`（跨模块帧）、`l`（包源码
+ `->` 标记）均已验证可用；断点记录本身是 (module, pc) 全局的，命中检测
不区分模块——缺的只是**设置时的跨模块解析**。

</details>

<details>
<summary>🧭 根因（已确认）</summary>

`dbg_cmd_b` 的三种形式都只在 `cf->module` 内解析：`b <func>` 扫
`m->funcs[0..num_funcs)`（本模块自有函数），`b <file>:<line>` 扫
`m->lineinfos`。导入函数/导入模块的行号信息不在当前模块的表里，故无法
解析。属调试器 v1 的既有设计缺口，非本轮名表改动引入的回归。

</details>

<details>
<summary>📋 最小复现（修复前）</summary>

```sh
mkdir -p /tmp/xdbg/test_pkg
koalac test/test_pkg/pkg_with/__pkg_with__.kl --cgen --write-klc --simple-ra \
    --package-name=test_pkg/pkg_with -o /tmp/xdbg/test_pkg/pkg_with.klc
printf 'from "test_pkg/pkg_with" import make\nfunc main() {\n    let r = make("cross")\n    print("done")\n}\n' > /tmp/xdbg/main.kl
KOALA_PATH=/tmp/xdbg:... printf 'b make\nc\nq\n' | koala --debug /tmp/xdbg/main.kl
# function not found: 'make'
```

</details>

### 修复方案

---

<details>
<summary>🛠️ 已实施</summary>

- `symtbl.c` 新增 `stbl_foreach_obj`（HashMapIter 按插入序遍历，visitor
  返回非零提前终止）；`modobj.c` 以 `kl_foreach_module` 封装全局模块表；
- `debug.c` 新增 `dbg_resolve_bp`（单模块解析：line 为 0 时按函数名 →
  首语句 pc，否则按 file:line → 语句起始 pc）与 `BpQuery` /
  `dbg_bp_query_visit`（跳过已搜过的当前模块，首命中即停）；
- `dbg_cmd_b` 的 `b <func>` / `b <file>:<line>` 先搜当前模块，未命中再
  遍历其余已加载模块；`b <line>`（纯行号）保持当前文件语义；`file:0`
  显式报 `no line 0`；
- 歧义策略：首命中生效（当前模块优先，其余按注册顺序），输出已含全路径
  可区分；命中路径无需改动（记录本就是 (module, pc) 全局）；
- 方法名是 mangled 名（如 `Res$use`）：`b Res$use` 可跨模块断，`b use`
  不命中（同模块亦然，属既有命名行为，已写入文档）。

</details>

<details>
<summary>✅ 验证</summary>

- 手工（pkg_with 覆盖层）：主模块帧下 `b make` / `b __pkg_with__.kl:47` /
  `:20` 均解析并命中；`p name` → cross、`bt` 跨模块帧、`l` 包源码 + `->`
  正确；`b Res$use` 可用；`b nosuchfunc` / `b nosuchfile.kl:99` 报错文案
  不变；重复设断报 `breakpoint 1 already at ...` 正常；
- 回归 `test_debug_cross_module.kl`：pkg_with 以 `--simple-ra` 重建进
  KOALA_PATH 覆盖层，命令喂入用 sh -c 包裹（issue-170 加固同款），覆盖
  跨模块 `b <func>` / `b <file>:<line>` / 命中 / `p` / `bt` / `l`；
- debug lit 718/718 + C 16/16；release lit 718/718 + C 16/16；
  asan lit 718/718 + C 15/15，无 ASan/LSan 报错。

</details>

<details>
<summary>⚠️ 关联发现</summary>

验证中发现 `__init__` 体内字段赋值语句（`name = _name` / `count = 0`）
整段无 lineinfo：`b <行>` 失败、`s` 步入显示调用方行号——另立
[issue-174](../issue-174.md)（issue-172 同族），不在本修复范围。

</details>
