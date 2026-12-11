# 156. GC `gc_mark` 跳过 old 块、不扫描其引用：`age_threshold` < 255 时会误回收

← 返回 [问题列表](issues.summary.md)

- [ ] 未修复：`age_threshold` 目前只有默认值 255，问题不会触发；修复方案待讨论

> 来源：评审 `docs/koala_gc_alloc.md` 时发现（2026-12-10），属于现有 `gc.c` 的行为，不是新设计引入的。新设计文档第 8 节沿用了同一个 old 分支，所以一并记录。P-local 分配器的前序记录见 [149](done/issue-149.md)。

---

### 详细描述

<details>
<summary><b>🐞 现象</b></summary>

`gc_mark`（`src/runtime/gc.c` 第 380 行）遇到 age 达到阈值的块时直接返回：

```c
if (hdr->age >= gc.age_threshold) return;
```

后面的扫描不会执行，所以这个块引用的对象不会被标记。如果这些对象只被 old 块引用，它们在这一轮里一直是 WHITE，sweep 会把它们回收，old 块里就留下了悬空指针。

</details>

<details>
<summary><b>🔍 根因初步分析</b></summary>

跳过 old 块的本意是分代：old 块每一轮都存活，不必重复扫描。但这样做有两个前提，现有代码都不满足：

- old 块引用的年轻对象要由别的方式保留，例如把 old 块当作根，或者用写屏障维护记忆集。
- old 块自己不能被回收，这一点已经满足，sweep 会跳过它们。

现在的实现只做了“跳过”，没有做“保留”。阈值是 255 时，普通块的 age 最大只到 254（sweep 里是 `if (hdr->age < 254) hdr->age++`），永远不会达到阈值，所以这个分支对普通块不起作用，只有 perm 块（age 为 255）会走到这里。perm 块不会被回收，它们引用的对象也都是 perm 的，所以目前没有问题。

</details>

<details>
<summary><b>🧪 最小复现示例</b></summary>

阈值没有对外的设置接口，`gc` 又是 `gc.c` 里的 static 变量，测试改不了。复现需要先临时把 `src/runtime/gc.c` 第 157 行的初始值改成 1，再跑下面的 koala 代码：

```kl
var keep = []

fn main() {
    var a = [1, 2, 3]
    keep = a          // a 存活，成为 old 块
    gc.collect()
    gc.collect()      // a.age >= 1，之后不再被扫描
    print(len(keep))  // a 的元素数组只被 a 引用，上一轮应已被回收
}
```

预期输出 `3`。有这个缺陷时，`a` 的元素数组已经被释放，这里读到的是已回收的内存，结果不确定，ASAN 构建会报 use-after-free。

</details>

<details>
<summary><b>📌 影响范围</b></summary>

- 当前不会触发：`age_threshold` 只在 `gc_init` 里设为 255，没有环境变量、CLI 选项或 setter 可以修改。
- 一旦有人把阈值调低（例如为了做分代 GC），就会出现野指针，而且错误发生在之后的任意时刻，很难定位。
- `docs/koala_gc_alloc.md` 第 8 节的 sweep 沿用了 old 分支，并新增了 `old_size` 统计。如果决定去掉分代，这部分可以简化。

</details>

---

### 修复方案

<details>
<summary><b>💡 方案 A：去掉分代捷径（建议）</b></summary>

删除 `age_threshold` 和 `gc_mark`、`gc_sweep` 里的 old 分支，所有存活块每一轮都正常标记。理由：

- 阈值现在固定是 255，这个分支对普通块本来就不起作用，删掉后行为不变。
- 代码更少，没有潜在的陷阱。
- 新设计文档里的 `old_size` 可以去掉，`used = alive_size + perm_size`。

代价是以后要做分代 GC 时得重新实现，届时需要连同写屏障一起设计。

</details>

<details>
<summary><b>💡 方案 B：把 old 块当作根</b></summary>

`gc_mark` 遇到 old 块时不直接返回，而是扫描它的子对象，只是不改它自己的颜色。这样是正确的，但每一轮都要扫描所有 old 块，分代节省扫描量的好处没有了，只剩下“old 块不用改颜色和累加 age”。

</details>

<details>
<summary><b>💡 方案 C：真正的分代</b></summary>

保留跳过，同时增加写屏障维护记忆集，记录“old 块指向年轻对象”的边，标记时从记忆集出发。这是完整的分代收集，需要改所有写入引用的位置，工作量最大，建议等 P-local 分配器完成之后再考虑。

</details>

<details>
<summary><b>✅ 建议新增的测试用例</b></summary>

在 `test/test-c/test_gc.c` 里增加一个用例：把阈值临时设为 1，分配一个容器块和一个只被它引用的子块，执行两轮 GC，然后断言子块仍然存活（头部颜色不是 FREE，内容没有变）。

采用方案 A 时，这个用例改为断言“存活多轮的块引用的对象不会被回收”，不再需要修改阈值。

新增测试属于代码修改，等讨论确定方案后再做。

</details>
