# kernel/mm — 待修

2026-09-03 对 kernel/mm 做的一次完成度审查。结论：**物理内存那一层是完整的，
虚拟内存那一层只有"预先映射"能用，按需分页整个不存在。**

能用的：伙伴分配器、zone/node、memmap、cpu-local、对象缓存与 kmalloc、
带 `VmMapOption::Commit` 的即时映射、VMA 树与预留、`ProtectionRanges`、
`VmaSet` 那套带增广的 B 树空隙查找。

下面按依赖顺序排，前面的不做后面的做不了。

---

## 1b. `ktl::xarray::XArray` 是一个编不出来的空壳（属 ktl，不属 mm）

`load()` / `store()` / `erase()` / `make_entry()` 四个方法**只有声明，从来没有定义**，
调用任何一个都是链接错误：

```
ld.lld: error: undefined hidden symbol:
  ktl::xarray::XArray<ktl::Allocator<char>, ...>::load(unsigned long)
```

本该定义它们的 `kernel/lib/ktl/include/ktl/xarray.tcc` 没有被任何文件 include，而且里面写的是
`Xarray`（小写 a）、`kMaxSlots`、`kSlotsBits`、`index_`、`owner_`、`node_` 这些当前
`xarray.hpp` 里不存在的名字，`Cursor` 也没声明过 `expand` / `create_slots` / `load` /
`descend` / `at_root` 中的任何一个——就算 include 进来也编不过。此外 `Entry::is_null()` 对
`BitFields` 做 `reinterpret_cast<usize>`，`cast_to<T>()` 把值当指针再解引用，`Node::set_entry()`
标着 `const` 却写 `slots`，`alloc_node()` 的形参个数两处不一致。

`VmPageList` 已经改用 ustl 的 B 树，所以 mm 不再依赖它。剩下的选择是补完还是删掉，
属于 `kernel/lib/ktl` 那条线。**在补完之前，不要有新的调用方**——编译期没有任何信号，
只有链接时才会发现。

## 2. 缺页做通之后剩下的两道墙（原第 2 条已修，见 `docs/changes/260903/mm.md` 第 8 节）

`VmMapping::fault()` 实现了，`page_fault_internal()` 那两处（空 `Arc` 解引用、字面量 `0`
当 `VmFault *`）也修了。但**硬件缺页仍然到不了这里**，这一处不属于 mm（另一处 `map_pages()` 忽略 `MapControl` 已修）：

- **`Thread::Current::fault()` 挡掉了所有内核地址**（`kernel/kernel/task/thread.cpp:712`）：

  ```cpp
  if (mm::is_kernel_address(va)) {
      return Status::NotFound;
  }
  ```

  于是 `#PF` → `x86_handle_page_fault()` → `Thread::Current::page_fault()` 这条链，对内核
  地址一律在第一行就返回，`VmAspace::page_fault()` 根本不会被调到。当前没有用户地址空间，
  所以**没有任何一个真实缺页能走到 VMM**。第 8 节那次验证只能改用
  `VmAspace::soft_fault()` 直接驱动。

  这道挡板在"内核映射一律预先 Commit"的前提下是合理的（内核缺页即是 bug）；那个前提
  现在不再成立了。修法要么按地址空间分派（内核地址走 `VmAspace::kernel_aspace()`），
  要么保留挡板但明确写下"内核不做按需分页"这条约束——两者都要 task 那条线拍板。
  **不定这件事，按需分页就只有内部接口能用。**

## 6. VMO 的数据操作全缺

`VmObjectPaged` 的数据操作已实现，仍缺写回：`VmObjectPaged` 的 `dirty_pages`、`write_back_preamble/postamble` 是
`Unimplemented`。

## 10. `ustl` 的 `BTree::erase(iterator)` 名不副实（属 ustl，不属 mm）

签名是 `auto erase(iterator pos) -> iterator`，和 `std::map` 一样，读起来像是 O(1) 摊还的
"删除并交回后继"。实现却是（`system/lib/ustl/include/ustl/collections/detail/btree.hpp:1376`）：

```cpp
auto next = pos; ++next;
next_key.emplace(key_of(*next));
erase(key);                                                        // O(log n)
return next_key.has_value() ? lower_bound_node(*next_key) : end();  // O(log n)
```

即"记下后继的键 → 按键删 → 重新查回去"。功能正确，但**成本是 O(log n) 而不是摊还 O(1)**，
所以任何边遍历边删的循环都是 O(k log n)，而标准库同样的写法是 O(k + log n)。

`erase(iterator, iterator)` 同理，它就是循环调 `erase(first)`。

要做成真的，需要节点算法在重平衡过程中维持一个有效的后继位置，而不是事后按键找回来。
这是共享容器里的精细改动，应当由 ustl 那条线认领，不要在 mm 里顺手改。

## 11. 零散

- `VmAspace::clone()`、`MemCache::alias()` 是 `Unimplemented`，属于尚未需要的功能。

## 10. 对象缓存：`m_node_caches` 为空是个二义状态，缺失的初始化不会被发现

严重度低（不影响当前功能），但它是一类缺陷的放大器，值得单独一条。

`MemCache::allocate(Gaf, NnId, CpuCache *)` 开头是：

```cpp
auto *const node_cache = m_node_caches[nid];
if (!node_cache) [[unlikely]] {
    // This cache keeps no slabs on that node.
    return nullptr;
}
```

这个 nullptr 同时表示两件完全不同的事：

1. **合法**：这个缓存按 `SLAB_NODES` 只在部分节点上放 slab，问到别的节点上就该说没有。
2. **缺陷**：`NodeCache::on_mem_cache_init()` 根本没跑，整个 `m_node_caches` 还是构造函数
   留下的一排零，这个缓存彻底不可用。

两者在这一行上完全同形，于是第二种情况既不断言也不报错，只是让该缓存的每一次分配都返回
nullptr，把错误推迟到第一个真正检查分配结果的调用方——中间隔了几个初始化阶段，现场离成因
很远。2026-09-03 那次 `NodeCache::on_mem_cache_init()` 被复制粘贴吃掉的缺陷正是这样表现的：
`MemCache::init()` 返回 `Ok`，`init_kmalloc()` 把八个 size class 全部"建成功"且
`DEBUG_ASSERT` 一声不吭，内核堆整个是死的，而第一条错误日志说的是 ThreadCache 建不出来。
详见 `docs/changes/260903/mm.md`。

修法：在 `MemCache::init()` 末尾（登记进 `GLOBAL_CACHES` 之前）加一条 `DEBUG_ASSERT`，
逐位比对 `SLAB_NODES` 与 `m_node_caches`——`SLAB_NODES` 里置位的每个 nid 都必须拿到一个
非空 NodeCache，没置位的必须是空。这样"初始化步骤漏掉"当场就响，而 `allocate()` 里那条
nullptr 快速返回也就重新只剩下第 1 种含义，注释才名副其实。

`create_boot()` 走的是同一个 `init()`，所以 kmalloc 的 size class 一并被覆盖。

一并可做（不值得单独一次构建—启动循环）：`MemCache::create()`（约 626 行）里还留着一处
`auto status = ...; if (Status::Ok != status)`，本文件其余地方已统一成单行
if-with-initializer，顺手扫掉。

## 12. `free_bootstrap16_buffer()` 释放了页却没有解除映射

`kernel/arch/x86/kernel/bootstrap.cpp`：`create_bootstrap16()` 为 AP 启动建了两处恒等映射
（`BOOTSTRAP16_BUFFER_BASE` 起 `MIN_BOOTSTRAP16_BUFFER_SIZE`，以及必要时另拷贝的 GDT 页），
而 `free_bootstrap16_buffer()` 只把三页交还给伙伴分配器，没有 unmap。

页被重新分配出去之后，这两处恒等映射仍然可写地指着它们——一个跨所有者的可写别名，
而且带 `Discache`。当前不暴露（没人再走那些地址），但它和第 10 条是同一种病：
释放本身无声，代价由下一个使用者付。

同一处还有一点值得核对：缓冲区是 `mm::EarlyMem::allocate()`（bootmem）拿的，
却用 `mm::free_frames()` 还给伙伴分配器。如果这几页在 handoff 时是作为 reserved
而从未进入伙伴分配器，这就是在释放一个它从未拥有的页。已确认它不是当前的卡死点
（见第 11 条），但没有确认它是对的。

非 mm 所有，同样列在这里备查。
