# object 待修项（2026-09-06）

## 2. `ProcessDispatcher::create_shared()` 只有声明没有定义

`create()` 已经实现（见 `docs/changes/260906/object.md`），`create_shared()` 没有。
它要的共享地址空间语义——两个进程共享用户半区的上半段，`SHARED_ASPACE_BASE` /
`SHARED_ASPACE_SIZE` 那一对常量就是为它留的——目前没有任何调用者，签名之外的部分
只能靠猜。等到有需求时再写。
