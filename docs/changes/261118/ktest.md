# ktest changes

## The runner becomes a Run object and the test records move into their classes (2026-11-18)

**Files**
- `kernel/lib/ktest/include/ktest/session.hpp` — new: `ktest::Run<Services>` owns one run's plan, shuffle order, summary and published test state; `list`, `execute` and `execute_death` are its methods, and logging and the clock come from the `Services` member
- `kernel/lib/ktest/src/runner.cpp` — the command keeps parsing and dispatch only and drives the static `Run<KernelServices> ACTIVE`; the run loop, the duplicate check and the shuffle log moved into `Run`; the second, never-used `gktl::Options` the command built on every call is gone
- `kernel/lib/ktest/include/ktest/run_stage.hpp` — moved from `src/run_stage.hpp` into the public headers, since `Run` (a header template) calls `run_hook`
- `kernel/lib/ktest/include/ktest/ktest.hpp`, `fixture.hpp`, `instantiate.hpp` — the record, the adapter and the per-test storage are static members of the generated test class (`Suite_Name_Test::record`, `::invoke`, `::storage`, `::records`) instead of namespace-scope variables named by token pasting
- `kernel/lib/ktest/include/ktest/environment.hpp`, `src/environment.cpp` — unchanged in the end: an unfinished rename of `SetUp`/`TearDown` to `set_up`/`tear_down` is reverted
- `kernel/lib/ktest/test/*.cpp`, `kernel/tests/ktest_fixture_test.cpp` — reach the records through the class members; every test environment's `SetUp`/`TearDown` carries `override`
- `kernel/lib/ktest/BUILD.gn` — lists the two new public headers

**Symptom**
None for the refactor itself: the format strings of the command's console lines are carried over unchanged, and the booted runs below match their expected summaries. The tree it started from was a half-finished copy of this change that compiled but failed 8 host tests: every `KtestEnvironment` walk-order case logged no stage at all, and three later cases saw a leftover framework error.

**Cause**
The procedural runner kept one run's state in namespace-scope variables (the plan, the shuffle buffer, the summary, a `RUNNING` flag) that free functions read and wrote, so nothing owned the invariant "only one run, and its state is valid only while it is entered". The test records were namespace-scope variables whose names were built by token pasting, so the record and the class it belonged to were tied together only by a naming convention.

The 8 failures came from the half-done rename. `Environment::SetUp` became `set_up`, but the test environments still declared `void SetUp()` without `override`. A non-`override` method with the old name compiles fine: it is just a new, unrelated method. The walk called the base's empty `set_up`, so no stage logged anything. The three cases that saw a leftover framework error read one global error counter that no case resets; they pass once the environments run again, so the error came from the broken environment cases, though which framework error it was was not traced.

**Change**
`Run<Services>` is the one owner of a run. `enter()`/`leave()` are the one-run-at-a-time guard, and `plan()` is what `ktest::option()` reads. The object stays in static storage because its shuffle buffer must not sit on the 16 KiB kernel stack the test bodies nest on. `Services` is a template parameter, so the run loop does not name the kernel logger or clock.

The rename was reverted instead of finished: `Fixture`'s stages are `SetUp`/`TearDown`, the GoogleTest authoring names the user chose on 2026-11-13, and an environment is the same idea one level up. Adding `override` to every test environment is what makes the compiler reject the next rename that misses a caller.

**Reference**
GoogleTest's `UnitTestImpl::RunAllTests` (`vendor/googletest/googletest/src/gtest.cc`) is the same shape: one object owns the run's state and walks the registry, and `testing::Environment` keeps `SetUp`/`TearDown` as virtual names.

**Verification**
`boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg, `ktest all` gave `ran=100 passed=84 failed=0 skipped=16`, and `ktest sel=all shuffle repeat=2 shard=0/2` gave `ran=100 passed=82 failed=0 skipped=18`. clang-tidy reports nothing new on the changed lines (the remaining four findings in `runner.cpp` are the linker symbols, unchanged since HEAD).

**Deliberately not done**
- `ktest sel=list` and `ktest sel=death` reject their own selection word. This is older than this change and recorded in `docs/repairs/261118/ktest.md`.
- `system/lib/hsien/include/hsien/environment.hpp` is still untracked and unused. Whether `Environment` belongs in hsien or in ktest is a design decision for the next step.
- The rest of the object-oriented refactor (the published state, the options, the environment registry, the command, and hsien's `Reporter` becoming an abstract base class) comes as separate steps of `.agents/tasks/ktest-hsien-oop/PLAN.md`.

**How it was found**
The host suite `ktest-test`, run against the half-finished tree before anything else was changed.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why did `void SetUp()` in a class derived from `Environment` compile after the base renamed it, and what single keyword turns that into a compile error?
- Why must `Run<KernelServices>` live in static storage rather than in `ktest_command`'s frame?
- What ties a test's record to its class when the record is a static member, that a token-pasted namespace-scope name did not?

## `ktest sel=list` and `ktest sel=death` stop rejecting their own selection word (2026-11-18)

**Files**
- `kernel/lib/ktest/src/runner.cpp` — the list and death shape checks count the words besides `sel=`
- `docs/repairs/261118/ktest.md` — deleted, its only item is this fix

**Symptom**
On the dbg image, `ktest sel=list` printed `ktest: ERROR ktest sel=list takes no options` and listed nothing, and `ktest sel=death` printed its usage line and ran nothing. `ktest all` and filter runs were unaffected.

**Cause**
`invocation.words()` holds every word after the command name, the `sel=` word included. The list branch required that count to be 0 and the death branch 0 or 1 (with `filter=`), so the selection word alone broke the rule. The checks were written for the positional grammar, `ktest list`, where the selection was not one of the option words, and were not updated when `sel=` came in (d84981e3).

**Change**
After the parse, `other_words` is the word count minus one when the line carried `sel=`, and the two shape checks use it. The rejected alternative was to compare against 1 and 1-or-2: that breaks again for a bare `ktest`, which carries no `sel=` word and means `sel=all`.

**Reference**
None, this project's own command grammar.

**Verification**
`boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg, `ktest sel=list` passes with 100 tests listed plus `ktest: DEATH KtestDeath.PanicsOnDemand`, and a bare `ktest` gives `ran=100 passed=84 failed=0 skipped=16`. `ktest sel=death` passes: `KtestDeath.PanicsOnDemand` reached its panic, on a fresh boot of its own.

**Deliberately not done**
The `MAX_RUN_OPTIONS` bound before the parse counts the `sel=` word too, so a line with `sel=` and 14 test options (15 words, which the console allows) is refused although the plan's array holds 14. No test passes that many options. The bound moves into the command object of a later step of `.agents/tasks/ktest-hsien-oop/PLAN.md`.

**How it was found**
Running `ktest sel=list` by hand while verifying the previous change.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a bare `ktest` need the subtraction to be conditional?
- Why does `ktest sel=death filter=X` carry exactly one word besides the selection, and what does a second one mean?
- What would an object that owns the parsed command line answer instead of a raw word count?

## hsien's Reporter becomes an abstract base class and a TestRegistry replaces run and the section functions (2026-11-21)

**Files**
- `system/lib/hsien/include/hsien/test.hpp` — `Reporter` is an abstract class with a pure virtual `report()`, its destructor protected and not virtual, copy and move deleted; `ReportFn` is gone; `TestRecord` gains `run(Reporter &)`, answering its failed-check count
- `system/lib/hsien/include/hsien/runner.hpp`, `src/runner.cpp` — `TestRegistry` holds the bounds of a run of records and offers `records()`, `empty()` and `run(Reporter &)`; the free function `run(begin, end, reporter)` is gone; `Context::check` drops its null checks, since a Context is always built from a reference
- `system/lib/hsien/src/section.cpp` — defines `TestRegistry::linked()`; `include/hsien/section.hpp` (`section_begin`, `section_end`, `run_section`) is deleted and dropped from `BUILD.gn`
- `system/lib/hsien/test/runtime_test.cpp`, `parameterized_runtime_test.cpp` — each declares a small Reporter subclass and runs through `TestRegistry`
- `kernel/lib/ktest/include/ktest/session.hpp` — `Run` owns a `FailureLines` reporter that holds its services; the static `current()` slot and `report_failure` are gone; `list`, `execute`, `execute_death` and `names_repeat` take registries
- `kernel/lib/ktest/src/runner.cpp` — asks `TestRegistry::linked()` for the live section and builds the death registry from its own section bounds; the death filter is set without a ternary
- `kernel/lib/ktest/test/host_shim.cpp`, `host_shim.hpp` — `REPORTER` is a `NoteFailures` subclass

**Symptom**
None, a design request: the user (2026-11-18) asked for ktest and hsien in object-oriented form, and chose an abstract base class for the reporter over a template parameter or a wrapped function pointer.

**Cause**
`Reporter` was a struct holding one function pointer: a virtual table written by hand. A function pointer carries no state, so `Run` kept a static `current()` slot just so its `report_failure` could find which run's logger to print through. The record loop was a free function over two raw pointers, and the linked section was reached through three more free functions, so "these records, and how to run them" had no owner.

**Change**
The reporter is now an object: the kernel's `FailureLines` holds a pointer to the run's services, so a failure reaches the right logger without any global. The cost is one indirect call per failed check, on a path that only runs when a test fails. The destructor is protected and non-virtual because nothing deletes a reporter through the base: they live in static storage or on the running frame. That makes a delete through `Reporter *` a compile error instead of a virtual destructor nothing calls. This differs from the fixtures, which dropped their virtuals on 2026-11-13: a fixture's stages run on every test, while the reporter is called only on a failure and is genuinely chosen per program (the kernel's console lines, the host suite's capture).

`TestRecord` stays an aggregate with public fields. The test macros place records in a linker section with designated initializers, and a record never changes after the build, so it is a value, not an object guarding an invariant. It gained the verb `run()` that the runner and the host shim used to spell as a one-record range.

**Reference**
GoogleTest's `TestEventListener` (`vendor/googletest/googletest/include/gtest/gtest.h`) is the same choice: failures go to an object with virtual hooks that the runner owns, not to a callback. `std::span` is the model for a registry that owns bounds and no storage.

**Verification**
`boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg: `ktest sel=list` lists 101 tests, `ktest all` gives `ran=101 passed=84 failed=0 skipped=17`, `ktest sel=all shuffle repeat=2 shard=0/2` gives `failed=0`, `ktest sel=Ktest*` gives `ran=21 failed=0`, and `ktest sel=death` passes on a fresh boot. hsien's two runtime tests are not in any GN target; both were compiled by hand with the prebuilt clang++ against `src/runner.cpp` and exited 0. The kernel's `FailureLines::report` was not exercised: no test in the tree fails. The host suite's `NoteFailures` covers the same Context-to-reporter path.

**Deliberately not done**
- `Environment` moving into hsien (the user's decision, 2026-11-18) is the next step, not this one.
- hsien's runtime tests are still not built by GN.
- `gn format` would rewrite the unrelated label `//system/lib/hsien:hsien` in `system/lib/hsien/BUILD.gn` to `//system/lib/hsien`; left as it is.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why could the function-pointer Reporter not reach the right run's logger without a global slot, and why can the class version?
- Why is `Reporter`'s destructor protected and non-virtual, and what would a virtual one buy here?
- Why is `TestRecord` left an aggregate with public fields while `Reporter` and `TestRegistry` are classes?

## Environment and its registry move into hsien, and ktest keeps only the walk (2026-11-21)

**Files**
- `system/lib/hsien/include/hsien/environment.hpp`, `src/environment.cpp` — new: `hsien::Environment` (virtual `SetUp`/`TearDown`, no-op defaults) and `hsien::EnvironmentRegistry`, a fixed table of `CAPACITY` 8 with `add()`, `entries()`, `dropped()` and `image()`, the image's one constant-initialized registry; copy and move deleted
- `system/lib/hsien/BUILD.gn` — the header joins `headers`, the source joins `hsien`
- `kernel/lib/ktest/include/ktest/environment.hpp`, `src/environment.cpp` — `ktest::Environment` is `using Environment = ::hsien::Environment`; `add_environment` forwards to `EnvironmentRegistry::image().add()`; `MAX_ENVIRONMENTS`, `internal::EnvironmentRegistry`, `internal::environments()` and the virtual `set_up_stage`/`tear_down_stage` are gone; `internal::EnvironmentRun` takes the registry it walks and frames each stage itself
- `kernel/lib/ktest/BUILD.gn` — `:environment` depends on `//system/lib/hsien` for the class and registry definitions
- `kernel/lib/ktest/include/ktest/session.hpp` — `Run::execute` reads the image's registry through its methods and hands it to the walk
- `kernel/lib/ktest/test/fixture_test.cpp` — each environment case builds a registry of its own instead of saving and restoring the global one; `RegistryReset` is gone

**Symptom**
None, a design request: the user (2026-11-18) chose to move `Environment` into hsien, and on 2026-11-21 chose to move only the class and the registry, leaving the walk in ktest.

**Cause**
The registry was a plain struct (`entries`, `count`, `dropped`) reached through a free function `internal::environments()` that returned a mutable reference to the global. Anything could write `count` without touching `entries`, and the host tests did exactly that: they copied the whole struct out and assigned it back to keep cases apart. The invariant "the first `count` slots are registered environments, the rest are empty" had no owner. The class and its registry also sat in ktest although nothing in them is kernel-specific: an environment is part of the test model, like a record, so a user-space framework over hsien would have had to copy them.

The stage virtuals `set_up_stage`/`tear_down_stage` were a second customization point that nothing in the tree overrode. Each existed only to frame `SetUp()`/`TearDown()` through ktest's `run_hook`, which is the walk's job.

**Change**
The registry is a class whose only writer is `add()`:

```cpp
// before
struct EnvironmentRegistry { Environment *entries[MAX_ENVIRONMENTS]{}; usize count{}; usize dropped{}; };
auto environments() -> EnvironmentRegistry &;
// after
class EnvironmentRegistry final {
  public:
    static constexpr std::size_t CAPACITY = 8;
    static auto image() noexcept -> EnvironmentRegistry &;
    auto add(Environment &environment) noexcept -> bool;
    auto entries() const noexcept -> std::span<Environment *const>;
    auto dropped() const noexcept -> std::size_t;
  ...
};
```

The image's registry is `constinit`, because registrations come from other files' dynamic initializers and the table must not wait for one of its own. Copy and move are deleted: the table holds addresses, so a copy would register every environment twice. That is also why the host tests stopped saving and restoring the global. `EnvironmentRun` now takes the registry it walks, so a case builds its own and never touches the image's.

The walk stays in ktest. Framing a stage means publishing ktest's run state so that a `KTEST_EXPECT` inside `SetUp` records against the run, and that state is ktest's. Moving the walk too would have needed a stage-framing interface in hsien for ktest to implement: one more base class and an indirect call, for a lifecycle no second framework uses yet. The stage names stay `SetUp`/`TearDown`, matching the fixtures, although hsien's other methods are snake_case.

**Reference**
GoogleTest's `testing::Environment` and `AddGlobalTestEnvironment` (`vendor/googletest/googletest/include/gtest/gtest.h`): the environment is part of the test model, and the runner walks it SetUp forward, TearDown in reverse.

**Verification**
Host `ktest-test` 71/71. `boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg with `kshell_run.py`: `ktest all` gives `ran=101 passed=84 failed=0 skipped=17`, `ktest sel=all shuffle repeat=2 shard=0/2` gives `failed=0`, `ktest sel=Ktest*` gives `ran=21 failed=0` (it includes the kernel test that asserts its environment was set up), and `ktest sel=death` passes on a fresh boot. clang-tidy reports nothing in the two new sources.

**Deliberately not done**
- The walk (`EnvironmentRun`) and its framing stay in ktest, per the user's choice.
- `ktest::add_environment` is no longer covered by a host test, since the cases now use registries of their own. It is a one-line forward, and the kernel test `ktest_fixture_test.cpp` registers through it and asserts that it was set up.
- `docs/design/261105/kernel-test-framework.md` still says `ktest::Environment`, which remains true as an alias; it is an accepted design and is not rewritten.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why must the image's registry be `constinit`, and what could go wrong if it had a constructor that ran at boot?
- Why does deleting the registry's copy constructor force the host tests to change, and why is that change an improvement?
- Why does framing a stage belong to ktest and not to hsien?

## The published test state becomes one ActiveTest object in static storage (2026-11-21)

**Files**
- `kernel/lib/ktest/include/ktest/active_test.hpp` — renamed from `run_state.hpp`: the `RunState` struct, the global `CURRENT_STATE` and seven `internal::` functions become `class ActiveTest` with a `Publish` scope, `bind`/`unbind`, `record_failure`, `skip` and read-only results, plus the image's one `inline constinit ActiveTest ACTIVE_TEST`; the seams left are `current_thread()` and `framework_error()`
- `kernel/lib/ktest/include/ktest/run_stage.hpp` — `run_hook` publishes through `ActiveTest::Publish`
- `kernel/lib/ktest/include/ktest/assertions.hpp` — `record_failure` forwards to the active test; `KTEST_SKIP` calls `ACTIVE_TEST.skip()`
- `kernel/lib/ktest/include/ktest/fixture.hpp` — SetUp's "did it skip" reads `ACTIVE_TEST.skipped()`
- `kernel/lib/ktest/include/ktest/session.hpp` — `run_test` and `execute_death` publish through the scope; the `RunState` member, `publish()`/`unpublish()` and the skip-reason copy loop are gone
- `kernel/lib/ktest/src/runner.cpp` — `OWNER_THREAD` and six seam functions are gone; it defines `current_thread()` and `framework_error()`
- `kernel/lib/ktest/test/host_shim.cpp`, `host_shim.hpp` — the duplicated `bind_context`/`record_skip` are gone; the shim defines the same two seams
- `kernel/lib/ktest/include/ktest/instantiate.hpp`, `BUILD.gn`, `README.md` — the header's new name
- `docs/repairs/261121/ktest.md` — new: the FAILED line's check count, found while moving the counter

**Symptom**
None, a design request (step 5a of the OOP refactor). The user chose on 2026-11-21 to keep the state inside the object in static storage rather than on the runner's stack.

**Cause**
The state a running test shares with its assertions was a public-field struct on the runner's stack, a global atomic pointer to it, a second global atomic for the owning thread, and seven free functions. Two invariants had no owner:

- "A test is published exactly when its owner thread is set" was kept by hand, as two stores in a row, in two places: `Run::publish`/`unpublish` and `run_hook`.
- "Only the owning thread touches the fields" depended on each caller checking the owner before dereferencing a pointer into another thread's stack. A worker thread that asserted after the runner had moved on would hold a pointer to a dead frame; only the order of the checks kept it from reading through it.

The kernel's `bind_context` and `record_skip` and the host shim's copies differed only in how they learned the current thread, so the logic was written twice.

**Change**
One object owns all of it:

```cpp
// before
struct RunState { hsien::Context *context; usize checks; bool skipped; char skip_reason[96]; };
inline std::atomic<RunState *> CURRENT_STATE{nullptr};
std::atomic<Thread *> OWNER_THREAD{nullptr};   // runner.cpp
// after
class ActiveTest final {
    class Publish;                              // begin() on entry, end() on exit
    std::atomic<void const *> m_owner{nullptr}; // null = nothing published
    hsien::Context *m_context{};
    usize m_checks{}; bool m_skipped{}; char m_skip_reason[96]{};
};
inline constinit ActiveTest ACTIVE_TEST;
```

Publishing and naming the owner are now one store, so the first invariant holds by construction. The state lives in static storage, so the only thing a stray worker thread ever reads is `m_owner`, an atomic in memory that always exists, and it is rejected there. The second invariant becomes "only `m_owner` is shared", which the class's layout states. One slot is enough because a run executes one test or stage at a time: `Run::enter` keeps runs exclusive, and no hook runs inside a test. The results stay readable after the `Publish` scope closes, which is what removed the runner's copy of the skip reason.

Option B, keeping the state on the runner's stack with `ActiveTest` holding only the pointer, was the smaller change, but it keeps the dangling-frame hazard that the order of checks guards against.

`begin()` resets the fields first and stores the owner last, so the owner never names a test whose fields are still the previous one's. Every access stays relaxed: the fields are read only on the owning thread, and a worker's read of `m_owner` only has to be untorn, not ordered.

The kernel's behaviour on misuse is the shared behaviour now. On the host, a body bound with no test published is reported instead of ignored, and `KTEST_SKIP` checks the owning thread too.

**Reference**
None, this project's own design. GoogleTest's `UnitTest::GetInstance()->current_test_info()` is the same idea, a process-wide current test that assertions reach without a parameter.

**Verification**
Host `ktest-test` 71/71. `boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg with `kshell_run.py`: `ktest all` gives `ran=101 passed=84 failed=0 skipped=17`, `ktest sel=all shuffle repeat=2 shard=0/2` gives `failed=0`, `ktest sel=Ktest*` gives `ran=21 failed=0`, and `ktest sel=death` passes on a fresh boot. `Ktest.SkipIsReported` prints its reason, which the runner now reads after the publish has closed.

**Deliberately not done**
- The wrong-thread path was not driven: no test asserts from a worker thread.
- The FAILED line's check count, which counts only failures, is filed as `docs/repairs/261121/ktest.md` item 1 rather than fixed here.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does storing the owner last in `begin()` matter, and what could a reader on the owning thread see if it were stored first?
- Why is one static `ActiveTest` enough, and what change to the runner would make it wrong?
- Why can every access to `m_owner` be relaxed?

## The runner's own words reach the tests' options again (2026-11-21)

**Files**
- `kernel/lib/ktest/src/runner.cpp` — the plan's option table is built from every word of the line except `sel=`, not from `values.passthrough()`

**Symptom**
`Ktest.ReadsShuffleOption`, `Ktest.ReadsRepeatOption` and `Ktest.ReadsShardOption` passed whatever the line said: `ktest sel=all shuffle=0x10 seed=17` reported OK although the seed it names (16) is not 17. The `ktest: OPTION` lines never listed `shuffle`, `repeat` or `shard`.

**Cause**
When the command moved onto `gktl::Options`, the table the tests read was filled from `Parsed::passthrough()`. Pass-through holds only the words no declaration claimed, and `shuffle`, `repeat` and `shard` are declared, so they never reached the table. Each of the three tests opens with `if (!ktest::has_option("shuffle")) return;`, a guard meant for runs that do not carry the word. With the word always missing, the guard always fired, and a test that checks nothing reports OK. This is the dangerous shape of a guard: it makes the test vacuous instead of failing. `RunPlan`'s own comment still promised "every word the run carried".

**Change**
The loop walks `invocation.words()` and splits each with `gktl::parse_word`, the same splitter the options parse uses, skipping only the selection:

```cpp
// before
for (auto const &word: values.passthrough()) { ... }
// after
for (auto const token: invocation.words()) {
    auto const word = gktl::parse_word(token);
    if (word.is_none() || word->name == "sel") continue;
    ...
}
```

`sel=` stays out because it names what to run, not how. The table's bound still holds: the line is refused earlier when it carries more than `MAX_RUN_OPTIONS` words.

**Reference**
None, this project's own design.

**Verification**
`boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg with `kshell_run.py`:

- `ktest sel=all shuffle=0x10 seed=16 repeat=2 expected_repeat=2 shard=0/1` prints an `OPTION` line for all five words, the three tests run and pass in both passes, and the summary is `ran=202 failed=0`.
- `ktest sel=all shuffle=0x10 seed=17` fails `Ktest.ReadsShuffleOption` with `expected 16, actual 17`. This shows the check now runs, and it is the first time the kernel's `FailureLines::report` was seen printing a `FAIL` line.

**Deliberately not done**
- The three tests still return silently when their word is absent instead of skipping. That is right for a plain `ktest all`, which carries no words.
- The option table becoming an object is the next commit.

**How it was found**
Reading the run-options code to introduce step 5b of the OOP refactor: `RunPlan`'s comment said every word, and the loop read `passthrough()`.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why did a missing word make the three tests pass instead of fail?
- What does `passthrough()` hold, and why is it the wrong source for this table?
- Why is `sel=` left out of the table?

## Run options become a TestOptions object that tests reach through ktest::options() (2026-11-22)

**Files**
- `kernel/lib/ktest/include/ktest/options.hpp` — `Option`, `parse_option`, `find_option` and the three free readers `has_option`, `option`, `option_usize` are replaced by `class TestOptions` (`add`, `has`, `get`, `get_usize`, `entries`) and the accessor `ktest::options()`
- `kernel/lib/ktest/include/ktest/run_plan.hpp` — `RunPlan` holds a `TestOptions` instead of a raw array and count
- `kernel/lib/ktest/include/ktest/session.hpp` — the `OPTION` lines walk `entries()`
- `kernel/lib/ktest/src/runner.cpp` — fills the table through `add()`, refusing the run if it is ever full; defines `options()`; the three free readers are gone
- `kernel/tests/ktest_test.cpp`, `ktest_fixture_test.cpp`, `port_test.cpp`, `thread_join_test.cpp`, `pm_node_test.cpp`, `timer_share_test.cpp` — read through `ktest::options().has/get/get_usize`
- `kernel/lib/ktest/test/options_test.cpp` — tests the class: order, the first of a repeated name, a full table, and both number faults
- `kernel/lib/ktest/test/plan_test.cpp`, `README.md` — the new spelling

**Symptom**
None, a design request (step 5b of the OOP refactor). The user chose on 2026-11-21 that tests read options through `ktest::options()` rather than keeping the free functions.

**Cause**
The table was a raw `Option[14]` plus a count inside `RunPlan`, written field by field by the runner, and read by three free functions that each reached into the global `ACTIVE.plan()` and repeated the same lookup. Nothing owned "the first `count` entries are the run's words". `parse_option` had been dead since gktl took over splitting, except for its own host test. `option_usize` printed through the kernel logger, so the number-parsing path could not be tested on the host at all.

**Change**
One class owns the table and its reads:

```cpp
// before
auto const rounds = ktest::option_usize("rounds", DEFAULT_ROUNDS);
if (ktest::has_option("big")) { ... }
// after
auto const rounds = ktest::options().get_usize("rounds", DEFAULT_ROUNDS);
if (ktest::options().has("big")) { ... }
```

`ktest::options()` is the one global entry point, like `ACTIVE_TEST`. It returns a const reference, so a test can read the run's words but not change them. `get_usize` reports a bad number through `internal::framework_error`, which the kernel prints as `ktest: ERROR ...`, so the console line is unchanged:

- `ktest: ERROR option "expected" is not a number: "many"`

That makes the class free of kernel headers, and the host suite now checks both fault lines. Option A, keeping the three free functions as forwards, would have left the test-facing interface as it was, and the step would have been a rename inside ktest.

**Reference**
None, this project's own design.

**Verification**
Host `ktest-test` 73/73 (two cases added). `boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg with `kshell_run.py`:

- `ktest all` gives `ran=101 passed=84 failed=0 skipped=17`.
- `ktest sel=all shuffle=0x10 seed=16 repeat=2 expected_repeat=2 shard=0/2` gives `failed=0`.
- `ktest sel=Ktest.ReadsRunOptions expected=42` passes.
- `ktest sel=Ktest.ReadsRunOptions expected=many` prints `ktest: ERROR option "expected" is not a number: "many"`. kshell_run counts that as a FAIL, because an ERROR line ends its read of the run; this is the intended outcome of a bad option.
- `ktest sel=death` passes on a fresh boot.

**Deliberately not done**
- `MAX_RUN_OPTIONS` is still compared against a word count that includes `sel=`; that belongs to the next step, the command as an object.
- The FAILED line's check count is still `docs/repairs/261121/ktest.md` item 1.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does `ktest::options()` return a const reference, and who is the one writer of the table?
- What made `get_usize` testable on the host after this change, when `option_usize` was not?
- Why does `add()` answer a bool even though the runner bounds the word count before calling it?

## The option bound stops counting the selection word (2026-11-22)

**Files**
- `kernel/lib/ktest/src/runner.cpp` — the `MAX_RUN_OPTIONS` check moves after the parse and counts the words besides `sel=`

**Symptom**
A run could carry at most 13 options alongside `sel=`, not 14: `ktest sel=X a1 ... a13 expected=42` (15 words, the console's full line) was refused with `at most 14 options, got 15`.

**Cause**
The bound was checked before the parse against `invocation.words().size()`, which includes the `sel=` word. The table it protects, the tests' options, holds every word except `sel=`. The check measured one thing and protected another, which is the same mistake the `sel=list` word count made (fixed 2026-11-18).

**Change**
The check now runs after the parse, against `other_words`, the count the list and death shapes already use:

```cpp
// before, ahead of the parse
if (word_count > MAX_RUN_OPTIONS) { ... word_count); return 1; }
// after, once the selection is known
if (other_words > MAX_RUN_OPTIONS) { ... other_words); return 1; }
```

A line longer than the console allows is still refused by the parse itself (`TooManyWords`), so moving the check after the parse leaves no gap.

**Reference**
None, this project's own design.

**Verification**
`boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. The build included other sessions' uncommitted build-config edits in this worktree. On dbg with `kshell_run.py`:

- `ktest sel=Ktest.ReadsRunOptions a1 ... a13 expected=42` (`sel=` plus 14 options) runs and passes.
- `ktest a1 ... a14 expected=42` (15 options, no `sel=`) is refused with `ktest: ERROR at most 14 options, got 15`.

**Deliberately not done**
- The command becoming a planning object is the next commit.

**How it was found**
Recorded as left over when the `sel=list` word count was fixed, and confirmed while introducing the command-object step.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Which table does `MAX_RUN_OPTIONS` protect, and which words go into it?
- Why is it safe to move the bound after the parse?
- What other check in this command made the same mistake, and how was it fixed?

## The ktest command line becomes a pure CommandLine object, and the command only enters, prints and dispatches (2026-11-22)

**Files**
- `kernel/lib/ktest/include/ktest/command_line.hpp`, `src/command_line.cpp` — new: `Selection`, `Request` (selection, filter, plan) and `class CommandLine`, whose `plan(words)` answers a `Request` or none with `refusal()` holding the console line; it owns the declared options, the parse and the answer
- `kernel/lib/ktest/BUILD.gn` — the header joins `headers`; a host-safe `:command_line` source set, linked by `:ktest`
- `kernel/lib/ktest/include/ktest/session.hpp` — `enter()`/`leave()` become the RAII `Run::Entry`
- `kernel/lib/ktest/src/runner.cpp` — `ktest_command` shrinks from about 130 lines of mixed checks to entering the run, printing a refusal, and dispatching on the selection; `RunOptions`, `LeaveRun` and `report_rejection` are gone
- `kernel/lib/ktest/test/command_line_test.cpp`, `test/BUILD.gn` — new: 11 host cases covering every selection and every refusal line
- `kernel/lib/ktest/include/ktest/active_test.hpp` — a comment names `Run::Entry`

**Symptom**
None, a design request (the last step of the OOP refactor). The user chose on 2026-11-22 the pure planning object with host tests over wrapping the function in a class.

**Cause**
`ktest_command` mixed three kinds of work in one function:

- decisions about the words: which selection, whether the shape fits it, and the plan's values
- effects: log lines and the global run
- kernel facts: the linked sections

Every rule's console line was a hard-coded `log::error` in the middle of it. The only way to test a rule was to boot a kernel and type the line. None of the ten-odd refusal lines had a host test, which is how the `sel=list` word count and the option bound each stayed wrong until someone booted the exact line.

**Change**
The decisions move into an object that has no side effect:

```cpp
// runner.cpp, after
auto const entry = Run<KernelServices>::Entry{ACTIVE};
if (!entry.entered()) { ... }
auto const request = COMMAND_LINE.plan(invocation.words());
if (request.is_none()) {
    log::error("ktest: ERROR {}", COMMAND_LINE.refusal());
    return 1;
}
switch (request->selection) { case Selection::List: ... case Selection::Death: ... case Selection::Live: ... }
```

`plan()` keeps the rules in the order the command applied them, so each line is refused for the same reason as before. The answer lives inside the static `CommandLine`, returned as `ustl::Option<Request const &>`, and `refusal()` gives its text, because the plan and the parse are a few kilobytes. Returning them by value would leave them in the command's frame for the whole run, on the one kernel stack every test body nests below. The linked-registry checks ("no tests are linked", duplicate names) stay in the command, since they need the kernel's sections.

`Run::Entry` replaces `enter()`/`leave()` plus the separate `LeaveRun` guard. Entering and leaving are now one object's constructor and destructor, so a return path that forgets to leave cannot exist.

Option A, splitting the same function into private methods, would have left every rule testable only by booting.

**Reference**
None, this project's own design. The split is the "functional core, imperative shell" pattern: decide in pure code, act at the edge.

**Verification**
Host `ktest-test` 84/84 (11 new `KtestCommandLine` cases). Writing them showed that gktl's rejection quotes a bad value without its name (`"0xzz"`, not `"shuffle=0xzz"`); the tests pin that. `boot_check.py --out out/ktest-oop`: build ok, dbg PASS 46/5/0, rel PASS 44/8/0 (7/7 required), host-tests 185/0. On dbg with `kshell_run.py`:

- `ktest all` gives `ran=101 failed=0`.
- `ktest sel=all shuffle=0x10 seed=16 repeat=2 expected_repeat=2 shard=0/2` gives `failed=0`.
- `ktest sel=Ktest*` gives `ran=21 failed=0`.
- `ktest sel=death` passes on a fresh boot.
- `ktest sel=list rounds=4`, `ktest sel=Ktest.* repeat=2` and `ktest sel=all shard=3/2` print the same refusal lines as before.

**Deliberately not done**
- On a kernel with no live tests, a line that breaks a rule is now refused for the rule before "no tests are linked" is reported; the old code reported the missing tests first for live runs. No image in the tree links no tests.
- The FAILED line's check count is still `docs/repairs/261121/ktest.md` item 1.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does `plan()` answer a reference into the object instead of returning the `Request` by value?
- Which checks stayed in `runner.cpp`, and what makes them impossible to move into `CommandLine`?
- What bug class does `Run::Entry` remove that `enter()` plus `LeaveRun` allowed?
