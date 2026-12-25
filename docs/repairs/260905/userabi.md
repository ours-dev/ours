# userabi / userboot — 待修

按严重程度排。已修的从这里删掉，改动记录在 `docs/changes/260905/userabi.md`。

---

## 2. 解压 BootFS 的那块帧永不释放

`materialize_kernel_package()` 按页分配整个解压后的内核包（当前约 0.5 MB，主要是 vmours
的 ELF），而 userboot 只需要其中 776 字节。等 ELF 的字节被拷进自己的帧之后，这块缓冲就该还
回去。现在它活到系统结束。
