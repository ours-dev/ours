# mm outstanding repairs

Found by a scan of `kernel/mm/` for one pattern: a framework written whole with one step in the middle never landed, in a form the compiler cannot catch. Five instances of it had already been fixed by the time this file was written (the empty node-creation lambda, the dropped root section table, the ignored `gaf`, the skipped `PmZone` members, and the hole cursor in `docs/changes/261026/mm.md`); what is below is what is left. Every item was confirmed by reading the code at the line given, not inferred.

Item numbers are not reused and the remaining items are not renumbered when one is fixed, so a gap in the sequence means that item has been done and the entries in `docs/changes/` that point at a number still point at the right thing. Fixed so far: items 1 and 2 (both 2026-10-27, `docs/changes/261027/mm.md`).

## 6. `FrameBuddy::is_mergeable()` trusts `role` without checking that the descriptor was ever initialised

**Severity**
Medium. Depends on nothing else being wrong, but it is the one place that could have caught every upstream mistake of this kind and does not.

**Symptom**
An uninitialised or reserved descriptor that reaches the buddy is accepted as a free buddy, and the merge then manipulates an intrusive list node that is not linked where the list believes. The failure is `__builtin_trap()` inside `ustl::collections::intrusive::detail::require()` — a bare `ud2` with no message, in `FrameBuddy::release()`, several frames away from whatever produced the bad descriptor.

**Cause**
`kernel/mm/include/ours/mm/priv/frame_buddy.hpp` checks `role() == Role::Pmm`, `order() == order`, and equal `zone()` and `nid()`. `role` is written in exactly one place, `insert_frame()`, so "role is Pmm" does mean "this descriptor is in a free list" — but that invariant has no assertion guarding it, and an all-zero descriptor reaches the check with every field readable and no way to tell it apart from a real one. `Flags::Initialized` exists precisely to distinguish them and is not consulted; neither is `Flags::Reserved`, which marks a frame nothing may hand out.

**Change**
Add `Flags::Initialized` set and `Flags::Reserved` clear to the checks. Both are reads of a field already loaded, so this costs nothing on the merge path. Consider promoting the span check in `FrameBuddy::release()` from `DEBUG_ASSERT` to `ASSERT` at the same time: it is the guard written for exactly this failure and it is compiled out of the build the images are verified with, which is the build where the trap was seen.

**Reference**
Linux `page_is_buddy()` in `mm/page_alloc.c` checks `PageBuddy(buddy)` — a flag set only by `set_page_buddy()` — rather than inferring membership, and `__free_one_page()` additionally runs `VM_BUG_ON_PAGE(bad_range(zone, page), page)`. The shape to copy is "a flag that only the insert path sets", which `role` already is; what is missing is the second flag that says the descriptor is real at all.

**Acceptance**
A kernel test that frees a deliberately uninitialised descriptor and gets a named assertion failure rather than a `ud2` from inside ustl.
