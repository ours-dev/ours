# heap 待修项（2026-09-08）

Item numbers are not reused and the remaining items are not renumbered when one is fixed, so a gap in the sequence means that item has been done and the references to `heap.md #N` elsewhere still point at the right thing. Fixed so far: item 3 (2026-10-27, `docs/changes/261027/mm.md`) and item 1 (2026-12-31, `docs/changes/261231/heap.md`). Nothing is left.
