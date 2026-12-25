# mm outstanding repairs

## 2. A page source cannot invalidate pages it supplied, and a pager page that is written stays in memory for good

**Severity**
Medium. Wrong content, or memory that never comes back, but neither is reachable today: no user-space file system creates a pager VMO.

**Symptom**
Latent, cannot be triggered today. Once one does: a file changed on the source's side is seen through the VMO as it was when the page was supplied, until the page is evicted by pressure and supplied again. And a page written through the VMO is never evicted, since there is nowhere to write it back: a program that writes through a pager VMO pins that much memory.

**Cause**
The pager interface has `supply` and `fail` (`.agents/tasks/archive/2610/user-pager/RESULT.md`) and no operation that drops a range, and nothing writes dirty pages back (`file_dirty_locked()` files a written page anonymous, which is what keeps eviction from losing the write). A pager page costs no write when it is dropped and one fetch when it is needed again, which is cheaper than a swap-out; a written one has no copy anywhere else.

**Change**
Two pieces of work, in this order: an operation on a pager VMO that drops the pages of a range, so that the source can say a file changed (the page queues can already do the dropping, `reclaim_page()`; what is missing is the call and its rights); then dirty tracking with a request to the source to write a page back before it is evicted (`Cursor::create_dirty_request()` is declared and not defined). Each is a design for the user to decide, with the pager's interface in front of them.

**Reference**
Zircon `zx_pager_op_range()` with `ZX_PAGER_OP_FAIL`, `ZX_PAGER_OP_DIRTY` and `ZX_PAGER_OP_WRITEBACK_BEGIN`/`END`, and `PageSource::RequestDirtyTransition()`.

**Acceptance**
A kshell test with a test pager: a page dropped by the source's call is supplied again with the new bytes on the next access; a page written, written back and then evicted is read back with what was written.
