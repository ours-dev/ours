# ktest

The kernel's test interface: `KTEST(Suite, Name)` declares a test, the
`EXPECT_*`/`ASSERT_*` family checks it, and the `ktest` console command runs a
selection of them on demand. It is a layer over the hsien runtime
(`//system/lib/hsien`), which owns the test records, their linker section, the
per-test context and the failure reporting; this library adds the declaration,
the assertions, the selection grammar and the command.

## Layout

    include/ktest/   public headers, reached as <ktest/...>
    src/             the runner and the `ktest` command
    test/            host-side tests, built with googletest

`filter.hpp`, `format.hpp`, `summary.hpp`, `fixture.hpp`, `instantiate.hpp` and
`environment.hpp` include no kernel header, so the host tests exercise them
without a booted kernel — the fixture and instantiation tests there drive the
real macro expansions; `ktest.hpp`, `assertions.hpp` and `active_test.hpp` are
the kernel-facing half and are compiled only for the kernel toolchain.

## Writing a test

```cpp
#include <ktest/ktest.hpp>

KTEST(Semaphore, WakesEachWaiter) {
    auto semaphore = MakeSemaphore(0);
    ASSERT_OK(semaphore.Post());
    EXPECT_EQ(semaphore.Count(), 1u, "after post, waits={}", 3);
}
```

A test is a `void()` body; the suite is a naming prefix with no state of its
own. `EXPECT_*` records a failed check and continues, `ASSERT_*` records it and
returns from the current function, `ADD_FAILURE`/`FAIL` record unconditionally,
and `KTEST_SKIP("reason")` marks a test this machine cannot exercise. Every thread
of a test may check, on any CPU, and each failed check is the test's; an
`ASSERT_*` returns from the worker's own function only. Skipping is the test
thread's alone.

A test that starts threads makes them in a `ktest::ThreadGroup`, which ends and
joins every one of them on whichever line the test returns. Declare it after
all the state its threads use, and give it the callback that makes them end:

```cpp
std::atomic<bool> stop{false};
ktest::ThreadGroup threads{[&] { stop.store(true); }};
auto *const worker = threads.spawn("spinner", spin_until, &stop, task::DEFAULT_PRIORITY);
ASSERT_NONNULL(worker);
auto _ = worker->resume();
ASSERT_TRUE(something);  // returning here stops and joins the worker
```

A test may pin itself and need not undo it: around each test the runner keeps
the test thread's affinities and base profile, and the scheduler's knobs
(`ktest::TestEnvironmentGuard`). `ktest::ScopedKnob` sets a knob for less than a
whole test.

A test must return with interrupts as it found them and no spin lock of its
own: the runner fails one that does not. An `ASSERT_*` under a lock is how one
is kept, since it returns from the function without releasing.

A suite whose tests share state declares a fixture instead, and each test takes
`KTEST_F`:

```cpp
class MyFixture : public ktest::Fixture<MyFixture> {
  public:
    usize ready{};

    void SetUp() {
        ready = 3;
    }

    void TearDown() {
        // undo SetUp; runs even after a failed check
    }
};

KTEST_F(MyFixture, ReadsWhatSetUpWrote) {
    EXPECT_EQ(this->ready, 3u);
}
```

The body is a member of a class derived from the fixture, so it reads the
fixture's members through `this`; the fixture must be default constructible and
its members the bodies touch are `protected:` or public, as in GoogleTest. The
object is built in static storage of its own for each run of the test, a
`repeat` pass included, and destroyed after it: constructor, SetUp, body,
TearDown however the body ended, destructor. `KTEST_SUITE_SETUP(MyFixture)`
and `KTEST_SUITE_TEARDOWN(MyFixture)` run once around all of the suite's tests,
and `ktest::Environment` stages registered through `ktest::add_environment` run
once around the whole run; both print nothing unless they fail. The details and
the failure semantics are in `fixture.hpp` and `environment.hpp`.

`EXPECT_EQ` compares its operands with the language's `==`, so two C string
literals compare as pointers, not characters; compare `std::string_view`s when
the content is what the check is about. `EXPECT_OK` is the spelling for a
`Status`, and prints the status through its `to_string`.

One body run over many values takes `KTEST_VALUE_PARAM` and `KTEST_P`, and one
body over many types takes `KTEST_TYPE_LIST` and `KTEST_T`. Each instantiation
is its own test named `Suite.Name/0`, `Suite.Name/1`, ... — the runner lists,
reports, times and filters them exactly like plain tests, and a filter token
names one instantiation by its suffix:

```cpp
KTEST_VALUE_PARAM(MySuite, int, MyValues, 1, 42, 99);

KTEST_P(MySuite, ReadsItsValue) {
    EXPECT_GT(GetParam(), 0);
}

KTEST_TYPE_LIST(MyTypes, (ByteBox, IntBox));

KTEST_T(MyTypes, SizeIsKnown) {
    EXPECT_GE(sizeof(T), alignof(T));
}
```

The body is a member of a class derived from the suite's param base (a
`ktest::Fixture` for `KTEST_P`), so `GetParam()` is the current table value;
`KTEST_F_P(MyFixture, Name)` composes it with a fixture, and the body sees the
fixture's `SetUp`-built members beside `GetParam()`. The value table and the
type list are constexpr declarations in the test file — nothing is allocated,
and the records are parts of the image. The details and the naming rules are
in `instantiate.hpp`.

A test whose whole report is the kernel dying takes `KTEST_DEATH(Suite,
Name)`: the body is expected to panic the kernel, and the panic is the
verdict. Its record is the same `hsien::TestRecord` a `KTEST` declares, but
in a section of its own — `.ktest.death` — that the live registry never
walks, so `ktest all` and a filter run never run one and a normal run's
SUMMARY does not count it. `ktest list` prints the death registry under
`ktest: DEATH` lines after the live tests. A body that returns without
panicking is reported FAILED: a death test that leaves the machine alive is
what failed.

```cpp
KTEST_DEATH(KtestDeath, PanicsOnDemand) {
    ours::panic("ktest: death test reached its panic");
}
```

The machine does not come back from a passing death test, so the host drives
one per fresh boot: `./ours ktest ktest death` reads the list off
one boot's `ktest list`, then reboots the image for each test, types its
name, and judges the boot — the panic report that follows the runner's
`ktest: DEATH` line passes, the command ending at its SUMMARY fails.

## Running

On the dbg image's kernel shell:

```text
ktest                 run every test
ktest all             same
ktest list            list the registry (also `ktest ?`)
ktest <filter>        run the tests whose full name matches the filter
ktest <selection> [name=value ...]   ... with options for the tests that read them
ktest death [filter]  run the death tests; the first panic ends the machine
```

A run may carry options after its selection: `name=value` tokens, or a bare
`name` for a presence-only flag. A test reads them through `ktest::options()`
-- `.get()`, `.get_usize()` and `.has()` -- always with a fallback of its
own, so `ktest all` and a bare `ktest <filter>` still run the ordinary
configuration:

```text
ktest Interrupt.* rounds=256
ktest TimerShare.* big
```

`ktest list` takes no options, and a test that does not ask for an option never
sees it. The value points into the console line and is only valid while the
test runs.

The filter is a `:`-separated list of `*`/`?` globs over `Suite.Name`; a token
beginning with `-` excludes. Each run ends with a `SUMMARY` line
(`ran=`, `passed=`, `failed=`, `skipped=`), which is what the host script
parses; `./ours ktest` knows the grammar and turns it into an exit
status.

## Building and testing

The library is `//kernel/lib/ktest`; its headers alone are
`//kernel/lib/ktest:headers`. The host tests are `//kernel/lib/ktest:tests`,
built and run by the host toolchain, not in the kernel:

```text
prebuilt/ninja/ninja -C out/bringup.x86 host/obj/kernel/lib/ktest/test/ktest-test
```

The kernel-side source set is built only by a kernel that links tests; the
dbg image's `vmours.with-tests` is that kernel.
