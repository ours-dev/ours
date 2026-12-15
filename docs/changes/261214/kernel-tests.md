# kernel-tests changes

## A test that checks what COW objects read while their tree changes (2026-12-14)

**Files**
- `kernel/tests/vmo_cow_stress_test.cpp` — `VmoCowStress.EveryObjectReadsItsOwnContentWhileTheTreeChanges`
- `kernel/tests/BUILD.gn`

**Symptom**
Latent: the per-node locks of a copy-on-write tree had no test that runs faults, clones and deaths of one tree together and looks at what they read.

**Cause**
The snapshot tests run on one thread, and `cowclone.bench mixed` runs beside itself without checking a page.

**Change**
A thread on each CPU, at most 8, works on clones of one origin. It writes, reads, faults, clones and destroys only its own objects, so it knows what each of their pages holds; the tree under them is shared. Checked: every read through an object and through every entry of a mapping, a writable entry after a write fault, and no writable entry on the source right after a clone. The threads of a round drop their objects together, so siblings die at once. One run is 8 rounds of 200 operations a thread: about 1,250 clones and 9,000 entries checked at 4 CPUs, 0.14 to 0.9 s.

Each object belongs to one thread on purpose. Threads writing one object would need a lock of the test's own around the write and the model, and that lock would hide the races the test is for.

**Reference**
None.

**Verification**
`ktest sel=VmoCowStress.*`, five runs each at 4 and 8 CPUs, with and without `lockdep_enable=true`, and one run each with 200 rounds: all passed, no lockdep report. `ktest all`: 114 run, 97 passed, 0 failed. `boot_check.py`: dbg PASS, rel PASS, 186 host tests passed.

That it can fail was checked by putting defects into `vm_cow_pages.cpp`, one at a time, at 4 and 8 CPUs:

| defect | caught |
|---|---|
| a clone leaves the source writable | every run, "writable entry after a clone" |
| a shared page is taken where it should be copied (objects of the test's size only) | every run, an assertion in the merge |
| a merge frees the pages the surviving child sees | every run, a wrong tag in a mapped page |
| a node dies without locking its sibling | every run, an assertion that the lock is held |
| `find_above()` lets an ancestor go before reading it (objects of the test's size only) | 1 run in 4, an assertion in the merge |
| `LockedPath` lets an ancestor go before reading it (objects of the test's size only) | never, in up to 2,000 rounds |

The last one cannot show in what is read: a run of lookups only maps neighbors, and a page it fails to find ends the run. What it could do is read a page list while a merge changes it, which the test did not hit.

**Deliberately not done**
Slices, pinned pages, large blocks, zero markers and decommit are not in the mix, and two threads never write one object.

**How it was found**
Recorded as a repair item when the per-node locks were merged.

**The user's prediction**
None.

**Three questions you should be able to answer**
- How does the test know what a page must hold without any lock of its own?
- Why does a defect in `LockedPath` not show as wrong content, while one in `find_above()` can?
- Why is every entry of the mapping checked, and not only the one faulted in?
