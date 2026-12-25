# sync 待修项（2026-09-24）

## 3. `acquire_common<true>` 的返回值和 `acquire()` 的循环含义冲突

`Mutex::acquire()` 把 `acquire_common()` 的返回值读作"还没拿到，再来一次"。但时间片延长那条
实例化（`TimesliceExtension<true>`）在拿到锁时返回的是 `set_timeslice_extension()` 的结果——
Zircon 里这个 bool 的意思是"延长设上了，释放时要清"，与"没拿到"无关。一旦有人走 `true` 这条路，
拿到锁、设上延长，就会被当成没拿到，再去抢一次自己持有的锁（见第 2 条）。

潜伏：`acquire()` 只实例化 `false`，`CriticalMutex` 还是空类。实现 `CriticalMutex` 之前要先把
这两个含义拆开（Zircon 的 `Acquire()` 丢掉返回值，`CriticalMutex::Acquire()` 才用它）。
