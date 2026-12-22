# comment-eyesight changes

## Title: eyesight comments removed and a linter enforces the rule (2026-12-17)

**Files**
- `scripts/lint_eyesight_comments.py` — new; pattern list, optional heuristic and `--audit`, `--fix`, pre-commit integration
- `.githooks/pre-commit` — runs the linter on staged C/C++/GN under the scan roots
- `.agents/skills/language/modern-cpp-development/SKILL.md` — comments are for non-obvious why, not one-line labels
- `docs/repairs/261217/comment-eyesight.md` — Fair hands-off and growing the pattern list
- Production sources under `kernel/` and `system/` touched in this sweep (scheduler, PI, arch APIC/PIC, mm, time, heap, gktl sketches, shell tests, and others) — delete short labels; keep lock-order and race blocks

**Symptom**
Latent for most hunks: comment text only. One functional gap: `WaitQueueBase::update_parked_thread_effective_profile()` had a comment where re-keying logic should have been.

**Cause**
Short comments that restate the next line go stale when the code changes and do not carry why. A stale `// recompute it's effective profile.` hid missing work between erase and re-insert on the waiter tree.

**Change**
Removed eyesight lines across the tree; kept multi-sentence comments that state invariants, lock order, or failure modes. Added automated detection for known shapes (`--all --fix`) and gate new ones on commit (`--changed --staged`). For parked waiters:

```cpp
// Before
auto _ = m_waiters.erase(m_waiters.iterator_to(waiter));
// recompute it's effective profile.
auto _ = m_waiters.insert(waiter);

// After
auto _ = m_waiters.erase(m_waiters.iterator_to(waiter));
thread->scheduler_state().recompute_profile();
waiter.m_queue_key.vdeadline = thread->scheduler_state().virtual_deadline();
auto _ = m_waiters.insert(waiter);
```

**Reference**
None, this project's own comment rule (CLAUDE.md and `modern-cpp-development`).

**Verification**
`python3 scripts/lint_eyesight_comments.py --all` exits 0. `python3 .agents/skills/verify/scripts/boot_check.py`: build ok; dbg PASS (48 passed, 5 skipped); rel PASS (46 passed, 8 skipped, 7/7 required); host-tests 186 passed; ktest 135 passed, 17 skipped.

**Deliberately not done**
Test narratives that explain ordering or syscall negative-test grouping beyond bare `// The handle.` labels. Blanket deletion of every short `//` line in tests or register header field comments. Fair was hands-off in this entry; a follow-up entry covers Fair once the user put it in scope for the goal.

**How it was found**
Goal-driven sweep: grep for imperative one-liners, manual read of PI and scheduler paths, orphan fragment after partial deletion in `thread.cpp`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is a pattern-list linter safer than deleting every `//` line under fifty characters?
2. What must `update_parked_thread_effective_profile()` do between erase and insert, and why is seq left unchanged?
3. When should a comment stay even though it is only one line long?

## Title: Fair eyesight comments removed and linter skip lifted (2026-12-17)

**Files**
- `kernel/kernel/task/fair.cpp` — delete eyesight labels; tighten put_prev / set_next notes; drop empty `vlag` stub `if`
- `kernel/include/ours/task/fair.hpp` — embedding rationale without an external OS name
- `scripts/lint_eyesight_comments.py` — `SKIP_FILES` emptied; more boot-path patterns
- `docs/repairs/261217/comment-eyesight.md` — Fair repair item removed

**Symptom**
Latent: comment text only. The empty `if (vlag != 0) { // Adjust the vlag. }` block carried no code and could mislead readers into thinking vlag adjustment already happened.

**Cause**
Fair was excluded from the sweep so kernel-design could keep the discipline with the user; eyesight labels on the next statement were left in place. The stub `if` was a placeholder that never gained a body.

**Change**
Removed one-line labels (`Adjust the vlag`, `Compensates the |object|`, and similar). Replaced garbled invariant notes with short why comments. Removed the no-op `if`. Cleared `SKIP_FILES` so Fair is gated like the rest of the tree.

**Reference**
None, this project's own comment rule (CLAUDE.md and `modern-cpp-development`).

**Verification**
`python3 scripts/lint_eyesight_comments.py --all` exits 0; `--audit` prints nothing. `python3 .agents/skills/verify/scripts/boot_check.py`: build ok; dbg PASS (48 passed, 5 skipped); rel PASS (46 passed, 8 skipped, 7/7 required); host-tests 186 passed; ktest 135 passed, 17 skipped.

**Deliberately not done**
Fair algorithm or EEVDF behavior changes beyond deleting the empty stub `if`. Long `///` derivations in `fair.cpp`. Test-file narrative comments elsewhere in the tree.

**How it was found**
User put Fair in scope for the `/goal` after the initial sweep; grep for known eyesight shapes in `fair.cpp`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why was the empty `vlag` `if` removed instead of only deleting its comment?
2. What does `set_next_object()` guard against with the `is_active()` dequeue check?
3. Why must `fair.hpp` not name another OS when explaining where `FairRunQueue` lives?

## Title: opportunistic test eyesight labels (2026-12-17)

**Files**
- `kernel/tests/pi_chain_test.cpp`, `kernel/tests/chain_spin_lock_test.cpp` — remove `The last thing this thread does with …` template lines
- `kernel/tests/page_source_test.cpp` — remove `The hand-over.` and `What take_pages() refuses.`
- `kernel/tests/vmo_decommit_test.cpp`, `kernel/tests/vmo_resize_test.cpp`, `kernel/tests/hotplug_test.cpp` — drop concurrent-test and round-setup labels
- `system/lib/ioservice/test/server_test.cpp`, `system/lib/ioservice/test/loop_server_test.cpp` — remove mock-fixture and `Nothing moved.` labels
- `system/lib/loop/test/loop_test.cpp`, `system/lib/launch/test/plan_test.cpp`, `system/lib/launch/test/process_launcher_test.cpp`, `system/lib/wire/test/wire_test.cpp`, `system/lib/protocols/test/process_test.cpp`, `system/lib/protocols/test/dev_test.cpp`, `kernel/lib/user_copy/test/user_copy_test.cpp` — same pass
- `system/lib/virtio/test/virtio_test.cpp`, `system/lib/volume/test/volume_test.cpp`, `system/service/acpi-route/test/acpi_route_test.cpp` — drop case labels where the `EXPECT`/`expect_rejected` line already states the case
- `kernel/tests/wait_queue_test.cpp`, `kernel/tests/sleep_test.cpp`, `kernel/tests/tick_replace_test.cpp`, `kernel/tests/timer_share_test.cpp`, `kernel/tests/tick_broadcast_test.cpp` — remove short `Last touch of |…|` lines; keep the `once the test sees this, it frees it` form
- `kernel/lib/acpi/test/table_set_test.cpp`, `kernel/tests/vmo_snapshot_test.cpp` — same pass on case headers
- `kernel/tests/vmo_pin_test.cpp`, `kernel/tests/vmo_contiguous_test.cpp`, `kernel/tests/page_reclaim_test.cpp` — bare `Looking is not using.` (the `///` and page-queue tests still spell out why)
- `kernel/tests/tick_replace_test.cpp`, `kernel/tests/irq_registry_test.cpp`, `system/lib/block-server/test/block_server_test.cpp`, `kernel/lib/acpi/test/numa_test.cpp`, `kernel/phys/lib/bootshim/test/legacy_memory_smoke.cpp` — repeated case labels
- `scripts/lint_eyesight_comments.py` — patterns for those shapes

**Symptom**
Latent: comment text only.

**Cause**
Stress tests repeated a thread-exit label before `EXPECT` groups that already name the fixture member. Ioservice test mocks used two-line headers before obvious `Log` / `vector` members.

**Change**
Deleted the labels; extended `EYESIGHT_LINE` so reintroduction fails `lint --all`.

**Reference**
None, this project's own comment rule.

**Verification**
`python3 scripts/lint_eyesight_comments.py --all` exits 0; `--all --audit` prints nothing on non-test paths.

**Deliberately not done**
Multi-sentence PI/COW/interrupt-line test narratives, `arch/asm.hpp` step labels, and `loop_test.cpp` Step N protocol comments.

**How it was found**
Continuation of the `/goal` sweep after the production tree was clean.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is `The last thing this thread does with |fixture|` eyesight even though it mentions synchronization?
2. When does a one-line test comment still carry why worth keeping?
3. Why does `--audit` skip paths under `test/`?

## Title: steady-state enforcement and last opportunistic test labels (2026-12-17)

**Files**
- `scripts/lint_eyesight_comments.py` — expanded `EYESIGHT_LINE` through the opportunistic sweeps
- Test and client sources touched in this continuation (protocol decode tables, ioservice `server_test` Open refusal rows, RPC `Silent` cases, and others listed in the prior entry's growing file list)
- `docs/repairs/261217/comment-eyesight.md` — cleared; acceptance criteria are met

**Symptom**
Latent: comment text only.

**Cause**
Short labels that restated the next statement or a table row duplicated `Case.what` strings, block comments, or `Mode::Silent` case names.

**Change**
Deleted plain labels; kept block comments that state check order, spec citations, overlap teaching, `loop_test.cpp` Step protocol lines, multi-line continuations, and `arch/asm.hpp` macro step notes. Production paths stay clean under `lint --all --audit`.

**Reference**
None, this project's own comment rule.

**Verification**
`python3 scripts/lint_eyesight_comments.py --all` exits 0; `--all --audit` prints nothing on non-test paths under the scan roots.

**Deliberately not done**
Blanket removal of every short `//` in tests where the line carries spec section references, truncation pairs, or macro state. Heuristic audit on test paths (would flag intentional lines).

**How it was found**
Continued `/goal` sweeps after the production tree and Fair were clean.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why keep one block comment on ioservice Open refusal tables after removing numbered row labels?
2. What proves a remaining one-line test comment is not eyesight?
3. When should a new eyesight shape be added to `EYESIGHT_LINE` versus left for human judgment?

## Title: production comments rephrased away from deferral tone (2026-12-17)

**Files**
- `kernel/kernel/time/tick_device.cpp`, `kernel/kernel/task/fair.cpp`, `kernel/kernel/task/scheduler_pi.cpp`
- `kernel/include/ours/task/schedule.hpp`, `kernel/include/ours/task/scheduler.hpp`
- `kernel/lib/kconcurrent/include/kconcurrent/chain_lock_transaction.hpp`
- `kernel/mm/include/ours/mm/object_cache.hpp`, `kernel/object/include/ours/object/process_dispatcher.hpp`
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp`
- `system/lib/protocols/include/prot/fshost.hpp`, `system/lib/ioservice/include/ioservice/loop_server.hpp`
- `system/public/ours/object.hpp`, `system/lib/ort/include/ort/startup_handles.hpp`

**Symptom**
Latent: comment text only. Several functional comments framed open work as low payoff or indefinite deferral (`not worth`, `for now`, `deliberately absent`, `nothing acts on it yet`, `no answer yet`), which steers readers away from implementing the missing pieces.

**Cause**
Comments written while features were partial often mixed real scope facts with subjective dismissal. That text is still there after the code around it moved on.

**Change**
Rewrote those blocks as factual scope and hook points: what is missing, which symbol owns the next step, what behavior runs today. Left technical `deliberately` where it states an invariant (lock order, ABI layout), not a scheduling decision. No test-file comment churn in this entry.

**Reference**
User direction (2026-12-17): prioritize functional modules over test labels; avoid comments that discourage agent or human exploration.

**Verification**
`python3 scripts/format_cpp.py` on each touched path: clean. Comment-only; boot not re-run for this entry.

**Deliberately not done**
Automated lint for deferral phrases. Further test `//` sweeps. Algorithm changes beyond `fair.cpp` comment edits near existing TODOs.

**How it was found**
Grep on non-test `kernel/` and `system/` for `not worth`, `for now`, `deliberately absent`, `no answer`, and similar after user feedback to shift focus off tests.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why keep a TODO in `fair.cpp` but drop wording like "Deliberately not calling" around the missing `recompute_effective_profile` definition?
2. How does `profile_changed_preempt` default interact with `on_thread_profile_changed()` today?
3. What is the difference between a deferral comment and a one-line scope fact (for example P1 `WaitAsyncOptions` vs P2 bits)?

## Title: discouragement lint and last production deferral phrases (2026-12-17)

**Files**
- `scripts/lint_eyesight_comments.py` — `--discouragement` on non-test C/C++ comments
- `.agents/skills/language/modern-cpp-development/SKILL.md` — deferral-tone rule and check
- `kernel/kernel/task/fair.cpp`, `kernel/mm/include/ours/mm/pm_frame.hpp`, `kernel/object/vma_dispatcher.cpp`
- `kernel/mm/object_cache.cpp`, `kernel/include/ours/time/timer.hpp`
- `kernel/object/include/ours/object/process_dispatcher.hpp`, `system/lib/virtio/include/virtio/virtio.hpp`

**Symptom**
Latent: comment wording only. Remaining `for now` / `no answer yet` / benefit-dismissal phrasing on functional paths after the first deferral pass.

**Cause**
Some lines described state machines with deferral idioms; others mixed scope facts with subjective dismissal. No automated check for the latter.

**Change**
Rewrote the listed comments as scope facts and hook points. Added `DISCOURAGEMENT_PHRASE` and `--discouragement` (non-test paths only, exit 1 on hit). Documented the rule in `modern-cpp-development`.

**Reference**
User direction (2026-12-17): prioritize functional modules; avoid comments that discourage exploration.

**Verification**
`python3 scripts/lint_eyesight_comments.py --all` exits 0; `--all --audit` and `--all --discouragement` print nothing.

**Deliberately not done**
Pre-commit hook for `--discouragement` (eyesight on touched lines remains the gate). Test-file deferral wording.

**How it was found**
Continued goal sweep after production eyesight was clean; grep for deferral idioms on non-test paths.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does `--discouragement` skip test paths while `--all` eyesight still scans them?
2. What is wrong with "ring holds no answer yet" on a virtio read path comment?
3. When is `for now` still acceptable in a comment?

## Title: external OS names removed from comments (2026-12-17)

**Files**
- `kernel/lib/syscall/src/{task,process,object}.cpp`, `kernel/include/ours/panic.hpp`, `kernel/lib/arch/include/arch/asm.hpp`
- `kernel/object/{process_dispatcher.cpp,include/.../suspend_token_dispatcher.hpp}`
- `system/public/ours/object.hpp`, `system/service/btreefs/btreefs.cpp`
- `system/lib/lockdep/include/lockdep/*` — Zircon cross-refs removed; broken sentence tails repaired after a bad auto pass
- `system/lib/concurrent/include/concurrent/chain_lock.hpp`
- `scripts/clean_external_comment_refs.py` — report-only scanner
- `.agents/skills/language/modern-cpp-development/SKILL.md`

**Symptom**
Comments named Zircon/Fuchsia or upstream file paths; some lockdep and chain_lock blocks were left as orphan fragments after an automated sentence drop.

**Cause**
Early port comments cited the reference kernel; a one-shot `--fix` script split on periods and deleted whole sentences, mangling adjoining text.

**Change**
Rewrote syscall and public-header comments in this tree's terms. Repaired lockdep and chain_lock documentation blocks by hand. The scanner now only reports; it does not edit.

**Reference**
CLAUDE.md comment rule (no Zircon/Fuchsia/Linux in code comments).

**Verification**
`python3 scripts/clean_external_comment_refs.py --all` exits 0.

**Deliberately not done**
Full comment inventory across every module; test-only external names except where the auto pass touched them; `fuchsia-boot://` string literals in component tests (code, not comments).

**How it was found**
User request to drop useless and external-reference comments; ripgrep for Zircon/Fuchsia.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does the external-ref scanner ignore `fuchsia-boot://` in string literals?
2. What went wrong with sentence-splitting `--fix` on lockdep headers?
3. Where should a design comparison to another OS be recorded instead of a comment?

## Title: production-wide comment gate for kernel and system (2026-12-17)

**Files**
- `scripts/lint_eyesight_comments.py` — `--production` (kernel/ + system/, non-test C++ only)
- `scripts/clean_external_comment_refs.py` — `--production` (same scope)
- `scripts/verify_production_comments.py` — one-shot verifier over the full set
- `system/lib/ustl/include/ustl/{box,rc,option}.hpp` — drop Rust name-drops in comments; dedupe `Arc` alias

**Symptom**
No automated proof that every non-test production file had been scanned; ustl headers still compared types to Rust in comments.

**Cause**
Earlier linters used `--all` (includes benches/tests) or manual grep samples.

**Change**
`--production` walks exactly the 1072 non-test C++ files under `kernel/` and `system/` (paths matching `tests/`, `test/`, `*_test.cpp`, and `*_test.hpp` are excluded). `verify_production_comments.py` runs eyesight, heuristic audit, discouragement, and external-ref scans on that set.

**Reference**
User direction (2026-12-17): cover all kernel and system C++ except tests.

**Verification**
`python3 scripts/verify_production_comments.py` exits 0 and prints `production C++ files: 1072`.

**Deliberately not done**
Rewriting every narrative comment in the tree; test-tree comments; GN under production paths.

**How it was found**
User requirement for full directory coverage.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Which path patterns does `--production` exclude as tests?
2. What four checks does `verify_production_comments.py` run?
3. Why is `Rust'?s` not in the external-ref regex?
