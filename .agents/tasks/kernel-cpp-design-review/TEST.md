# kernel-cpp-design-review: TEST: kernel/lib/ktest and kernel/tests

Paths are relative to ``. `verified` = I opened the lines and followed the path by reading; `judgement` = opinion about shape. No build or test was run. Counts are from grep or small scans over `kernel/tests/*.cpp` (98 files) and are approximate where marked "~".

## Coverage

**kernel/lib/ktest.** Read fully: all headers in `include/ktest`, `src/`, README, BUILD.gn; host tests `host_shim`, `filter`, `format`, `options`, `session`, `summary`, and the first 400 lines of `fixture_test`. Not opened: `command_line_test`, `plan_test`, `instantiate_test`, the bodies of `matcher_test`, `fixture_test` after line 400.

**kernel/tests, opened in part or whole.** All `*_test_access.hpp`, `turn_log.hpp`; affinity, balancer, block_weight, chain_lock_transaction, chain_spin_lock, charge, count_watch, deadline_balance, deadline_pi, deadline_pi_stress, deadline_sched, event_ring (three excerpts of a long file), fair_debt/lag/pick/profile/request, handoff, hotplug, interrupt, interrupt_line, irq, irq_revoke, ischedule, memory_pressure, override_stress, page_reclaim, page_source, pager, pi_chain (excerpts), placement, preempt, rwlock_pi, sched_checker, sched_stress (excerpt), semaphore, sleep, steal, steal_policy, thread_join, vmo_cow_stress, vmo_decommit, vmo_resize.

**Declaration outline and grep only (bodies not read).** activity_counter, bti, bti_stress, counter_vmo, cpu_local, dispatcher, handle_revoke, idle, irq_controller, irq_domain, irq_registry, keep, kernel_stack, large_page, mutex_handoff, mutex_stress, page_queues, pi_chain_stress, pin_lines, pm_zone, port, resource, rwlock_stress, sampler_claim, sched_domain, string_patch, tick_broadcast, tick_fallback, timer, timer_share, tlb_shootdown, user_copy, vm_address, vmo_contiguous, vmo_pin, vmo_runs, vmo_snapshot, vmo_zero.

**Grep hits only, or a few lines around one.** dpc, ioport, irq_rcu, pm_node, tick_replace, the `vma_*` tests, wait_queue, wait_queue_key, wake_place, yield_to, the `ktest_*_test` smokes. `fake-kernel/fake_kernel.cpp` was not opened.

## Shape of the subsystem

- `ktest` is a kernel adapter over hsien. `KTEST` puts a constant `hsien::TestRecord` in `.hsien.tests`; the runner walks the section.
- `Run<Services>` (`session.hpp`) is one static object. It owns the plan, shuffle order, summary and failure printer. `Services` supplies log, clock and `atomic_context`.
- `ActiveTest` is a static singleton the assertion macros record into, framed by `Publish` and `BindScope`.
- `SuitePlan` decides when suite hooks fire; `EnvironmentRun` frames the whole run.
- Every test body runs on the console shell's thread. What a body does to that thread (affinity, knobs) outlives the body.
- `kernel/tests` has no shared support layer except `turn_log.hpp` and the test-access headers. Each file has its own poll, deadline, spawn, join and pin helpers.
- Lifetime convention: state shared with a thread lives on the heap, is freed only after a successful join and is leaked otherwise. It is written in comments, not in a type, and several files break it (TEST-1, TEST-3).

## Findings

### TEST-1 [Bug] [High] A failed check returns while a live thread still points into the test's stack frame
`kernel/tests/deadline_pi_test.cpp:271-289` (verified by reading; not reproduced)

Sequence:
1. `SpinFlag hog_flag` is a local (:271). `hog`, at HIGHEST_PRIORITY, is pinned to `remote` and spins on `hog_flag.stop`.
2. The spawn of `target` returns null, so `ASSERT_NONNULL` returns (:284); or `wait_until` times out at :277.
3. Nobody sets `stop`. The frame is reused by the next test while `hog` still reads it.
4. `hog` either spins on `remote` until reboot or stops when unrelated stack bytes become non-zero.

The same shape, each with an early return between resume and join:
- `deadline_pi_test.cpp:446-489`: `owner_spin`, `w_loose`, `w_tight`. Four `ASSERT_TRUE(wait_until(...))` follow. The waiters write their result into the popped frame. T-0043's text names the ASSERT "loose waiter parked" as one that did fail, so this path has been taken. Also :341 and :600.
- `deadline_sched_test.cpp:251-287`: `long_spin`, and the slots after it; also :323-343 and :371.
- `deadline_balance_test.cpp:258-295`: `stop`, `workers`; also :107, :172, :347.
- `event_ring_test.cpp:1417-1448`: `ws` is handed to a thread in an INFINITE `WaitSend`. `ASSERT_TRUE(drain_cq)`, `ASSERT_OK(enter_ring)` or the 3 s `ASSERT_OK(join)` returns with the sender parked. Also :800 and :828.

A bounded join followed by a normal return has the same hole, only after a timeout: `irq_revoke_test.cpp:452-492` (`hold`, `owner`, `dispatch`), `hotplug_test.cpp:235-241` (`PinnedArg`, read again by the thread after its sleep), `charge_test.cpp:170-192`.

Refuted, and correct as written: memory_pressure, page_source, pager and page_reclaim also pass locals, but their `finish()` ends the wait and then joins without a deadline. `pi_chain_test.cpp:603` passes a local `args[]`, but the worker copies it on entry; only a worker that starts after the 20 s give-up is exposed.

### TEST-2 [Bug] [High] A failed check leaves the shell thread pinned, or a scheduler knob changed, for every later test
Verified by a scan of pin/restore pairs, then by reading the sites. A test pins `Thread::Current` with `set_cpu_affinity_hard` and restores it on its last line; an ASSERT, FAIL or return between them skips the restore. 16 tests:

| File | pin → restore (early exits) |
|---|---|
| deadline_balance | 91→132 (108), 156→213 (173,177), 246→314 (253,267,270,282,295), 333→397 (336,351,363,379) |
| deadline_pi | 270→316 (275,284), 326→388 (329,333,343,354), 398→436 (401,406,416) |
| deadline_sched | 152→187 (165), 193→237 (212), 247→308 (254,263,275,287), 318→363 (330,343), 395→429 (398,406) |
| handoff, ischedule, override_stress | handoff 56→100 (63); ischedule 69→123 (79,90,111), 139→168 (152,162); override_stress 166→216 (173,176,196,208) |

Two of them also leave a system-wide knob changed: `deadline_balance_test.cpp:253→311` leaves the minimum-runnable knob at 3, and `:336→393` leaves `BalancePeriodMs` at 10.

Harm: one failure changes the machine that later tests measure. A pinned shell thread makes later placement, steal and balance tests run from one CPU, so the second failure points at the wrong subsystem. The runner does not notice: `AtomicContext` (`kernel/lib/ktest/include/ktest/session.hpp:32-38`) compares only spin locks and interrupts. `override_stress` admits it in a comment ("Left pinned if the test fails").

`balancer_test.cpp:98`, `placement` and `affinity` restore before they assert, which is correct.

### TEST-3 [Bug] [Medium] State is deleted after a join whose failure is only recorded
Verified. `EXPECT_EQ(t->join(nullptr, join_dl), Status::Ok)` does not return, and the next lines delete what the thread uses. 9 sites: `deadline_pi_test.cpp:387, 435, 504, 571, 627, 684, 728`, `deadline_pi_stress_test.cpp:153`, `deadline_sched_test.cpp:428`.

Sequence at `deadline_pi_stress_test.cpp:138-153`: a worker blocked in a mutex misses the shared deadline `join_dl`; the EXPECT records it; `delete arena` frees the `sync::Mutex` it is queued on; the later release or wake walks freed memory. The test that should report a hang corrupts the heap instead. The usual form in the tree is `if (!joined) { log; leak; return; }` (`interrupt_line_test.cpp`, `reap`).

### TEST-4 [Bug] [Medium] `ktest sel=all shuffle` is refused on the current image
`kernel/lib/ktest/include/ktest/run_plan.hpp:32`, `session.hpp:128-132, 386-387`.

`MAX_SHUFFLE_TESTS` is 256, and a run with more linked tests answers "ERROR ... shuffle plans at most 256". The image `out/bringup.x86/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests` has 335 records: (`__hsien_tests_end` 0x2fa208 − `__hsien_tests_start` 0x2f82a0) / 24. The count is of all linked tests, before the filter, so a narrow `sel=` does not help. Size verified with `llvm-readelf`; the refusal follows from the code and was not run. I found no ticket or repair item for it.

Root cause: a hand-kept capacity duplicates a number the linker already knows. Replacement (L): draw the order from the section instead of storing it. A keyed permutation of `[0, count)` needs no array:

```cpp
// before                                    // after
if (count > MAX_SHUFFLE_TESTS) { error }     auto const order = Permutation{count, m_plan.seed};
shuffle(std::span{m_order, count}, seed);    ...
index = m_order[pos];                        index = order.at(pos);
```

The `SHUFFLE ... order=` line is a host contract (`tools/ours/test/verdict.py`), so its text must stay. It can be logged index by index only if the logger can continue a line; otherwise `m_shuffle_text` is the one remaining sized buffer. If that is too much, the smaller step is a larger constant plus a boot-time check against the section size, so the limit fails loudly when crossed. The order a given seed produces would change. 1 user (`Run::execute`), 1 host parser.

### TEST-5 [D] [High] The thread handle `Thread::spawn` returns has no owner
- **Requirement.** A caller that starts a thread must be able to pass it state, and that state must outlive the thread on every way out of the caller.
- **Current state.** `kernel/include/ours/task/thread.hpp:133-145`: `spawn(name, StartRoutine, void *arg, ...) -> Self *`. The comment says "join() or detach() frees it, and one of them must be called". Nothing in the type records whether that happened, what `arg` is, or who owns it. The comment also names the captureless lambda as the intended adapter.
- **Evidence in tests.** 184 `void *arg` thread entries in 58 files; 174 `static_cast<X *>(arg)` in 59 files; 155 `Thread::spawn` in 64 files; ~40 local spawn-and-pin wrappers in ~33 files; ~32 local join wrappers; 40 files explain a leak in comments. TEST-1 and TEST-3 are this contract broken.
- **Constraints.** No exceptions. `spawn` allocates and can fail. The thread does not run until `resume()`. Affinity, address space and slice are set between the two. Some production threads are never joined.

### TEST-6 [D] [Medium] The scheduler's accounting invariant is checked only from outside
- **Requirement.** Per CPU, the cached load, runnable count and deadline utilization must equal the sum over the queued and running members, and a test must be able to ask whether they do.
- **Current state.** `kernel/tests/scheduler_test_access.hpp` (352 lines, ~35 functions) is a friend in `scheduler.hpp:337`, `fair.hpp:214`, `deadline.hpp:30`, `scheduler_state.hpp:249, 375` and `thread.hpp:539`, and includes the private `kernel/kernel/task/scheduler_impl.hpp`. `accounting_matches` recomputes the invariant from `m_fair.m_queue`, `m_deadline.m_queue`, `m_curr_thread` and `m_profile`. I found no equivalent in `scheduler.hpp`, `fair.hpp` or `deadline.hpp`.
- **Harm.** The rule for who counts is written twice, and the copy in the test must follow each layout change of three classes. `set_slice` writes `Timeslice::m_base` and `m_extension` directly, so the tests put a thread in a state no production path is shown to produce. `charge_cpu` constructs a `RunQueueGuard` only for its side effect.
- **Constraints.** Must be read under `m_rqlock`; `fair.*` is the user's own; `accounting_matches` has 9 call sites in 5 files.

### TEST-7 [D] [Medium] A thread's inherited and effective profile has no public reader
- **Requirement.** Priority-inheritance tests must see what a thread inherits and what it ends up with, consistently with the lock that guards them.
- **Current state.** `OwnedWaitQueueTestAccess::profile_of` (`kernel/tests/owned_wait_queue_test_access.hpp`) forwards to the private `OwnedWaitQueue::profile_of` (`owned_wait_queue.hpp:423`). It returns a `Profile const &` with no lock held; `thread.hpp:613-614` says the PI lock guards base and inherited, and both locks guard effective. Public readers exist only for effective discipline and weight (`scheduler_state.hpp:279, 310`). About 40 uses in tests.
- **Harm.** Tests read a guarded structure through a bare reference. T-0044 records the DeadlinePi tests reading an inherited profile too early. The same header re-implements the park protocol (`park_without_edge`, with thread-safety analysis off), so a change to the lock order in `park_and_assign_owner` must be repeated there by hand.
- **Constraints.** The PI lock is a chain lock taken inside a transaction. `inherited_is_the_owned_sum` (`owned_wait_queue.hpp:420`) already exists as a private self-check.

### TEST-8 [D] [Medium] Test seams are part of the production interrupt interface
- **Requirement.** Tests must play an interrupt, read a pin's mask, revoke a line, and hold a waiter at a chosen point.
- **Current state.** `kernel/include/ours/irq/mod.hpp:97-107` exports five `*_for_test` functions, implemented in `kernel/kernel/irq/mod.cpp:96-172` with no build condition. Uses: `handle_irq_for_test` 17, `is_masked_for_test` 21, `revoke_line_for_test` 4, `unmark_dying_for_test` 3, `root_source_exists_for_test` 1; none outside `kernel/tests`. `InterruptDispatcher::set_interleave_hook_for_test` (`interrupt_dispatcher.hpp:204`, `interrupt_dispatcher.cpp:18-32`) is one global function pointer read on each wait and ack of every interrupt object.
- **Harm.** Any kernel code can call `unmark_dying_for_test`, which undoes a step of the revoke state machine. The hook carries no context, so each test adds its own global beside it (`HELD_WAITER`, `COMPLETION_TARGET`) and pairs set/clear by hand: `interrupt_test.cpp:350-353`, `interrupt_line_test.cpp:737-739, 758-760`.
- **Constraints.** The comment at `mod.hpp:97` wants the seams to keep production's reader scope and line guards. The hook runs with L2 released.

### TEST-9 [L] [High] One scope type for what a test changes on its own thread and on the knobs
Fixes TEST-2 (judgement on shape; counts verified). The guard already exists many times: a knob guard ×5 (`balancer_test.cpp:361`, `count_watch_test.cpp:67`, `sched_checker_test.cpp:66`, `steal_policy_test.cpp:36`, `steal_test.cpp:105`) and a self-pin guard ×6 (`balancer`, `block_weight:190`, `count_watch:53`, `hotplug:667`, `sched_checker`, `steal_test.cpp:494`). About 30 more sites pin by hand. No pin guard saves the previous mask; all write `cpu_all_mask()` or `cpu_possible_mask()`.

```cpp
// before                                              // after
self->set_cpu_affinity_hard(CpuMask::of(here));        PinnedHere const pinned{here};
ASSERT_NONNULL(hog, "...");   // leaves it pinned      ASSERT_NONNULL(hog, "...");
...
self->set_cpu_affinity_hard(cpu_all_mask());
```

`PinnedHere` saves `scheduler_state().cpu_affinity().hard_mask()` (a public reader, `scheduler_state.hpp:82`). `KnobSetting` moves out of `steal_test.cpp` unchanged. Home: a support header in `kernel/tests` beside `turn_log.hpp`. ~40 sites. Separately, `AtomicContext` could also compare the thread's hard mask, which would have reported all of TEST-2; that adds a console line, so check the host parser first.

### TEST-10 [L] [Medium] One typed worker that owns its state, stops it and joins it
Fixes TEST-1 and TEST-3 in tests without touching `Thread` (TEST-5 stays open). A move-free test type holds heap state and the thread, and its destructor asks the state to stop, joins, and frees or leaks:

```cpp
// before                                         // after
SpinFlag hog_flag{};                              Worker<SpinFlag, spin_worker> hog{"dlpi/hog", remote, profile};
auto *hog = Thread::spawn(..., &hog_flag, ...);   ASSERT_TRUE(hog.started());
ASSERT_NONNULL(hog);                              // any return from here stops and joins it
...stop.store(true); EXPECT(join)...
```

The entry becomes `auto spin_worker(SpinFlag &) -> i32`; the `void *` cast lives once, in the captureless lambda inside `Worker`. The destructor needs a way to end the wait, so the state supplies `request_stop()`; a state that cannot be stopped (a parked waiter) must be leaked, which the type then does in one place. First users: the sites of TEST-1 and TEST-3 (~25), then the 58 files with `void *` entries as they are touched. `balancer_test.cpp` `Spinners` is a local version of the same idea.

### TEST-11 [L] [Medium] `poll_until` and `deadline_after` are copied across files
Verified by comparing bodies. `poll_until(Condition)` with the same body is in 15 files (dpc:56, fair_debt, fair_lag, fair_profile, hotplug:95, interrupt:120, interrupt_line, page_source:86, pager:79, sched_checker:54, semaphore:66, sleep:59, thread_join:60, wait_queue:74, wait_queue_key:134). ~11 more use other names (`wait_until`, `poll`, `settle`, `until`, `settles_at`, `eventually`, `spin_until`, `spin_wait_until`). `deadline_after` is in 9 files. The timeout has ~8 names (LOST_AFTER, STUCK_AFTER, TIMEOUT, WAIT_WITHIN, JOIN_WITHIN, GIVE_UP...) with values from 5 to 60 s.

```cpp
template <typename Condition>
auto poll_until(Condition const &condition, Duration within = LOST_AFTER, Duration every = POLL_INTERVAL) -> bool;
```

Two functions are needed, not one: sleeping (`poll_until`) and spinning (`spin_until`, for a caller with preemption off or one that must not leave its CPU). ~26 definitions go away; call sites keep their text where the name matches.

### TEST-12 [L] [Medium] `KTEST_F` has its own copy of the fixture lifecycle, and the documents disagree about it
`kernel/lib/ktest/include/ktest/fixture.hpp:276-301` (`run_fixture`) and `:328-353` (`KTEST_F`) (verified).

- `KTEST_P` and `KTEST_F_P` go through `run_fixture`: a fresh object per run, constructed and destroyed. `KTEST_F` repeats the setup/skip/failure logic inline on one static `instance` that is never reset, so a `repeat` pass runs on what the last pass left.
- The comment above `KTEST_F` documents that; the comment above `run_fixture` says it is "the lifecycle one `KTEST_F` adapter runs"; `instantiate.hpp:173` and README:70 say "a fresh object per record" and "a fresh one per test".
- The README example (:49-61) derives from `ktest::Fixture` and writes `void SetUp() override`. `Fixture` is a CRTP template with no virtuals, so the example does not compile. `fixture.hpp` also has two sentences that stop midway.

Replacement: `KTEST_F::invoke` becomes `run_fixture<Test>(context, storage, [](Test &t) { t.ktest_body(); });`, as `KTEST_P_INSTANTIATE` does (`instantiate.hpp:140`), and the README example is corrected. 1 macro; the only `KTEST_F` users are the framework's own smokes, so nothing depends on the old state. This changes documented behaviour under `repeat`, so confirm it with the user.

### TEST-13 [L] [Low] `Buffer` and the `record_*` pairs in ktest
`format.hpp:28-105`, `assertions.hpp:35-113`, `matchers.hpp:46-75` (verified). `Buffer` is three public pointers with six free functions around it. Its rule (one byte kept for the terminator) is held by callers, each repeating `char storage[MESSAGE_ROOM]; auto buffer = make_buffer(storage, sizeof(storage));` (9 times). Each of the four recorders exists twice, differing only in the author's message.

```cpp
// before: char storage[..]; make_buffer; append(buffer, x); ... record_failure(location, finish(buffer));
// after
Message message;                       // owns the array and the cursor
message.append(expression).append(": expected ").append_value(expected);
message.append_author(author...);      // nothing when the pack is empty
record_failure(location, message.text());
```

10 construction sites (`command_line.hpp:78` keeps its text as a member, so `Message` must be usable as one). The message text must not change.

### TEST-14 [L] [Low] Each ASSERT macro is the EXPECT macro plus `return`
`assertions.hpp:121-227`: TRUE, FALSE, NULL, NONNULL, COMPARE and OK are written twice, and THAT again in `matchers.hpp` (verified). One body with the exit as a parameter keeps `source_location::current()` and the `#condition` text at the call site:

```cpp
#define KTEST_CHECK_TRUE(on_failure, condition, ...)                                    \
    do { if (!(condition)) { KTEST_RECORD_MESSAGE(...); on_failure; } } while (false)
#define EXPECT_TRUE(...) KTEST_CHECK_TRUE((void)0, __VA_ARGS__)
#define ASSERT_TRUE(...) KTEST_CHECK_TRUE(return, __VA_ARGS__)
```

7 pairs; no call site changes. `KTEST_DEFINE` and `KTEST_DEATH_DEFINE` (`ktest.hpp:35, 70`) differ only in section and class suffix, and neither uses its `line_number` parameter; the two suite-hook macros (`fixture.hpp:362, 385`) are likewise twins.

### TEST-15 [L] [Low] The run's selection predicate is written twice, and `SuitePlan` depends on both agreeing
`session.hpp:155-160` and `:173-176` (verified). `SuitePlan` counts the tests of a suite with one copy; the loop skips with the other. `fixture.hpp:104-106` states that the counts must match, since the teardown hook fires when `remaining` reaches zero. If one copy changes, a suite teardown runs early or never.

```cpp
auto const selected = [&](hsien::TestRecord const &record, usize const index) {
    return matches_filter(record.name, filter) && in_shard(index, m_plan.shard.m, m_plan.shard.n);
};
auto suites = internal::SuitePlan{hooks, records, selected};   // spans, not four pointers
...
if (!selected(record, index)) { continue; }
```

1 function; the two pointer pairs (`fixture.hpp:111-113`, `session.hpp:113-114`) become `std::span` in the same edit.

### TEST-16 [L] [Low] The five fair tests and the three VMO stress tests share one scaffold each
Verified by reading the scaffolds side by side. `Case` + `start()` + spinner routine + `join` + `finish(Case *)` is in fair_debt:109-250, fair_lag:98-205, fair_pick:92-172, fair_profile:101-160 and fair_request:92-203; `is_a_start_of` and `wait_for_a_turn` are in both fair_debt and fair_profile. In the VMO tests, `Rig` (vmo_decommit:93, vmo_resize:94) and the stress `Worker` with its random source (vmo_cow_stress:82, vmo_decommit:348, vmo_resize:337) are near copies. Once TEST-10 and TEST-11 exist, most of each scaffold is a use of them; move what is left (`Rig`, `is_a_start_of`) to a header beside `turn_log.hpp`. 8 files. Do this last.

## Repeated patterns

| Pattern | Count | Example |
|---|---|---|
| `void *arg` thread entry with `static_cast` | 184 entries / 58 files | `fair_debt_test.cpp` `worker_routine` |
| Hand-written `while (!flag) { sleep or spin; time check }` | ~100 loops / 46 files, beyond the named helpers | `charge_test.cpp:180` |
| `auto _ = Thread::Current::sleep_for(..., Interruptible::No)` | 142 / 58 files | `balancer_test.cpp` |
| Spawn + affinity + resume wrapper | ~40 / ~33 files; argument order differs (`interrupt_test.cpp:139` puts the CPU last, `affinity_test.cpp:111` first), and some detach | `irq_revoke_test.cpp:222` |
| `is_parked(thread)` under the PI lock | 6 files | `interrupt_line_test.cpp:189` |
| "First CPU that is not this one" lambda | ~9 files | `deadline_pi_test.cpp:46` |
| Digits, hex or char copies written by hand in ktest although `std::format_to_n` is in use there | 4 | `session.hpp:337-353, 371-378` |
| Real suites that use `ktest::Fixture` | 0; only the framework's smokes | `ktest_fixture_test.cpp` |

## Deliberate, keep

- The CRTP `Fixture`, `hsien::Reporter` as the one virtual, `ActiveTest` in static storage, and the free helpers `matches_filter`, `shuffle`, `in_shard`, `parse_*` (settled in `.agents/tasks/ktest-hsien-oop/PLAN.md`).
- The console lines of ktest, which the host parses.
- Leaking shared state when a thread does not come back: right for a wedged thread. The finding is that it is not enforced.
- `finish()` in memory_pressure, page_source and pager, which ends the wait and then joins without a deadline, so stack state is safe there; `GateRestore` in `memory_pressure_test.cpp:111`, a good model of a restoring scope.
- `turn_log.hpp`; captureless chip tables such as `COUNTING_CHIP` in `irq_test.cpp` (constexpr ops tables are settled).
- Function-pointer records in `.hsien.tests` and `.ktest.suite_hooks`: the linker section needs constant data.
- `NN of NN checks failed` counting only failures is already recorded in `docs/repairs/261121/ktest.md` item 1; the code still has it.

## Fair

No bug found in `fair.cpp` or `fair.hpp` from this side; they were seen only through `SchedulerTestAccess`. What the tests need from them is in TEST-6.

## Questions about scaffolding

1. Fixtures, `KTEST_P`, `KTEST_T`, suite hooks and environments have no user outside the framework's smokes. Are real suites meant to move to them, or are they there for later?
2. `KTEST_F` keeps its object between `repeat` passes by a documented choice. Is that wanted, given that README promises a fresh one (TEST-12)?
