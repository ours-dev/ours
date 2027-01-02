# Techniques by situation

Read this while shaping an interface, not after. Each technique answers one
question about a rule somebody can break. Find the question in the index, read
its entry, and take the lightest technique that answers it.

What the compiler accepts is in [cpp26.md](cpp26.md). Techniques used together,
with whole examples, are in [combinations.md](combinations.md). Every example
here compiles with the kernel's flags, and every "refused" was seen to be
refused (2027-01-02).

## How to use it at design time

1. List the rules of the thing you are designing. A rule is any "must", "only",
   "never", "after", "at most" or "not while" you would put in a comment, every
   "cannot happen" in a states table, every precondition on a lock or context.
1. Look each one up below, and give it the strongest holder that fits:

   | Strength | Held by                              | The breaker finds out  |
   |----------|--------------------------------------|------------------------|
   | 1        | the type has no such value or function | cannot write it      |
   | 2        | a type, `requires`, annotation, `static_assert` | on compiling  |
   | 3        | `ASSERT` at the one place that owns it | on the first run that does it |
   | 4        | a comment                            | when the kernel breaks |

1. Write down, for each rule left at 3 or 4, which technique you looked at and
   why it does not fit. "Another CPU changes the state" is a reason. "It would
   be more code" is one only with the code in view.
1. Drop every technique that no rule asked for.

## Index

**A caller can pass the wrong thing**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Two arguments of one type can be swapped              | [strong type](#strong-type) |
| A value needs a check before use, and it is checked again and again | [checked value](#checked-value) |
| The call reads `f(x, true, false)`                    | [named choice](#named-choice) |
| Some argument types must be refused                   | [constraint](#constraint), `= delete("reason")` |
| A struct must be safe to copy out byte for byte       | [layout proof](#layout-proof) |

**A call is right only from somewhere, or only at some time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Only class Y may make or call this                    | [passkey](#passkey)   |
| The caller must hold lock L                           | `TA_REQUIRES(L)`      |
| The caller must be inside a read section, or have preemption off | [proof token](#proof-token) |
| `a()` must come before `b()`, and `b()` only once     | [typestate](#typestate) |
| Something must be undone on every way out             | [scope](#scope)       |
| Several steps, and a failure undoes the ones done     | [rollback](#scope)    |
| Every caller repeats the same protocol around its work | [with-function](#with-function) |
| A reference must not outlive what it points into      | [lifetime bound](#lifetime-bound) |

**One piece of code for several types**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| The algorithm is one, the types are many              | [constraint](#constraint) and a template |
| Some types can do more                                | [optional capability](#optional-capability) |
| One decision in the algorithm changes per user        | [policy](#policy)     |
| Unrelated classes want the same members               | [mixin](#mixin)       |
| The template is emitted many times                    | [thin template](#thin-template) |
| The variation is a value: a name, a member, an option | [constant argument](#constant-argument) |

**Which code runs is known only at run time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| One of a closed set of kinds, each with its own data  | [variant](#variant)   |
| One of a closed set, same data                        | `enum class` and `switch` |
| Any type that has these methods                       | [`ustl::Dyn`](#erased-interface) |
| A driver family chosen at boot                        | [ops table](#ops-table) |
| The caller gives a piece of code                      | [callback](#callback) |

**Something must be complete, or known before run time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Every enumerator needs a row, sorted, no overlap      | [checked table](#checked-table) |
| A list of types drives dispatch                       | [type list](#type-list) |
| Entries come from files that do not know each other   | [section registry](#section-registry) |
| An identifier is derived from a name                  | [constant argument](#constant-argument) |

**Memory, bits and order**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Hardware or wire bits                                 | `ustl::BitFields`, [layout proof](#layout-proof) |
| Two small fields must change together                 | [packed atomic](#packed-atomic) |
| An optional part must cost no bytes when absent       | `[[no_unique_address]]`, see [policy](#policy) |
| An object is in a list and may not allocate           | `ustl::collections::intrusive` |
| A global needs construction later than start          | `ustl::LazyInit`, else `constinit` |
| A loop keeps an index, a neighbour or a run           | [view](#view)         |
| A service handles many requests that wait             | coroutine, `system/lib/svc_coro`, user space only |

## A caller can pass the wrong thing

### Strong type

An `enum class` over the integer, with no enumerators, is a distinct type that
costs nothing and converts only when asked. `VirtAddr`, `PhysAddr`, `VIrqNum`
and `HIrqNum` (`system/public/ours/types.hpp`) are these: a hardware interrupt
number does not pass for a virtual one.

- Fits: identifiers, addresses, indices into different tables, two units.
- Does not fit: a count used in arithmetic everywhere. The casts hide more than
  the type shows.
- When the type needs its own operations, use a class with one private member,
  and default `operator<=>`.

### Checked value

Check once, at the edge, and let the type say that it was checked. The only way
to get one is the function that checks, so nothing behind it checks again.

```cpp
class PortRange final {
  public:
    [[nodiscard]]
    static constexpr auto try_from(u32 const base, u32 const count) -> ustl::Option<PortRange> {
        if (count == 0 || base >= NUM_PORTS || count > NUM_PORTS - base) {
            return ustl::NONE;
        }
        return PortRange{base, count};
    }

    [[nodiscard]]
    constexpr auto base() const -> u32 {
        return m_base;
    }

    [[nodiscard]]
    constexpr auto end() const -> u32 {
        return m_base + m_count;
    }

  private:
    static constexpr auto NUM_PORTS = u32{65'536};

    constexpr PortRange(u32 const base, u32 const count) : m_base(base), m_count(count) {}

    u32 m_base;
    u32 m_count;
};
```

- Fits: anything from user space, firmware or a command line; a CPU number that
  may be `INVALID_CPU_NUM`; a page-aligned length.
- Does not fit: a fact that another CPU can change after the check. That needs
  the lock in the signature, not a type.

### Named choice

An `enum class : bool` or an options mask in place of a `bool` parameter. The
call then says `Masked::Yes`, and two such arguments cannot be swapped. A pair
of functions is better still when callers always pass a literal.

Leave a `bool` alone when it is the value being stored: `set_present(bool)`.

## A call is right only from somewhere

### Passkey

`friend class Y` opens every private member to Y. A key opens one function: only
Y can make the key, and the function asks for one.

```cpp
template <typename... Owners>
class Key final {
  private:
    friend Owners...;

    // Not defaulted in the class: an aggregate could be made by anybody with {}.
    constexpr Key() {}
};

class WaitQueue;
class Scheduler;

class Thread {
  public:
    auto set_blocked_on(Key<WaitQueue, Scheduler>, WaitQueue *queue) -> void;
};

class WaitQueue {
  public:
    auto park(Thread &thread) -> void {
        thread.set_blocked_on({}, this);
    }
};
```

- Fits: a constructor that must be public for the storage that builds it
  (`TickBroadcast`'s comment says "only for_device() makes groups"), or one
  setter in a class that would otherwise befriend three others.
- Does not fit: two classes that are one mechanism in two parts. `friend` says
  that honestly.
- Costs nothing at run time once inlined. Nothing in the tree uses it yet, so
  propose it with the site.

### Proof token

A parameter the function never reads, whose type exists only while the needed
condition holds. `irq::Domain::find_line()` takes an `IrqRcuReadGuard const &`.
Two additions close the holes: refuse a temporary guard, and tie the result to
the guard.

```cpp
class ReadGuard;
class Line;

[[nodiscard]]
auto find_line(u32 id, ReadGuard const &guard [[clang::lifetimebound]]) -> Line *;
auto find_line(u32 id, ReadGuard const &&guard) -> Line * = delete ("name the guard");
```

- `lifetimebound` follows a pointer, and a `Result` that is returned whole. It
  loses a pointer taken out of a `Result`: this compiles and outlives the
  guard: `return find_line(id, guard).unwrap();`. `irq::Domain::find_line()`
  returns a `Result`, so there the two additions leave that hole open.
- Fits: a context with no lock object to annotate: an RCU read section,
  interrupts off, preemption off, "on this CPU".
- Does not fit: an ordinary lock. `TA_REQUIRES` says which lock, which a token
  cannot: a guard of another object's lock is the same type.

### Typestate

One type for each state. A step consumes its object with `&&` and returns the
next, so a function that is wrong in a state is not a member of it.

```cpp
class SealedRun;

class [[nodiscard]] OpenRun final {
  public:
    OpenRun() = default;
    OpenRun(OpenRun &&) noexcept = default;

    auto append(u64 const page) -> void {
        m_sum += page;
    }

    auto seal() && -> SealedRun;

  private:
    u64 m_sum = 0;
};

class [[nodiscard]] SealedRun final {
  public:
    explicit SealedRun(Key<OpenRun>, u64 const sum) : m_sum(sum) {}

    [[nodiscard]]
    auto sum() const -> u64 {
        return m_sum;
    }

  private:
    u64 m_sum;
};

auto OpenRun::seal() && -> SealedRun {
    return SealedRun{{}, m_sum};
}
```

- Fits when all three hold: one owner at a time, the steps go one way, and the
  state is known where the code is written. Builders, a transfer that is filled
  then drained, a device being probed, a request answered once.
- Does not fit an object that others reach: a `Thread`'s state changes under a
  lock from another CPU. That is an enum, one owner, and the states table.
- A moved-from object can still be named. clang-tidy's `bugprone-use-after-move`
  is on in this tree and reports it; the compiler alone does not.
- `VmPageSpliceList` has three such states and asserts them at run time. It
  cannot move, since its first chunk is inside it, so a move is what the
  redesign would have to give it.

### Scope

What must be undone is an object whose destructor does it. Three shapes:

| Shape                                   | Use                                |
|-----------------------------------------|------------------------------------|
| a guard type                            | the pair has a name: `AutoPreemptDisabler` |
| `auto undo = gktl::defer([&] {...})`    | the undo is local to one function  |
| the same, then `undo.cancel()`          | rollback: cancelled on success     |

A batch that flushes on the way out is the same idea (`TlbShootdownBatch`).
Members are destroyed last first, so their order is the undo order. Mark the
constructor `[[nodiscard("...")]]`, as `logz4::LogDomain` does: an unnamed guard
ends on its own line. Locks use `Guard`; do not write another.

### With-function

One function takes the protection, finds the object, maps the failure, and runs
the caller's work: `irq::with_line(domain, id, [&](Line &line) {...})`.

- Fits when three or more callers repeat lock, look up, check, act.
- Does not fit when the caller must act on two objects at once, or keep the
  result. Return a guard then.

### Lifetime bound

`[[clang::lifetimebound]]` on a parameter, or after a member function's
qualifiers for `this`, says the result points into it. The compiler then refuses
a result that outlives a temporary. It sees one expression, not the whole
program, so it backs up ownership and does not replace it. Put it on each
accessor that returns a view, a reference or a pointer into its object.

## One piece of code for several types

### Constraint

A `concept` names what a template needs of its argument. Give it meaning, not
one expression: `TableDeposits` names four operations and its comment says what
each promises, which the compiler cannot check.

```cpp
template <typename T>
concept Clock = requires(T const &clock) {
    { clock.now() } -> std::same_as<u64>;
};

template <typename T>
concept StoppableClock = Clock<T> && requires(T &clock) {
    { clock.stop() } -> std::same_as<void>;
};

template <Clock T>
auto shut_down(T &) -> void {}

template <StoppableClock T>
auto shut_down(T &clock) -> void {
    clock.stop();
}
```

- The second overload wins only because `StoppableClock` is written with
  `Clock` in it. Two `constexpr bool` variables, or the same expression written
  twice, do not rank, and the call is ambiguous.
- Put a concept on the type that models it: `static_assert(Clock<Hpet>);` beside
  the class. The error is then there, and not in the first caller.
- One user is not a concept. A plain type is clearer.

### Optional capability

`if constexpr (requires { &Driver::suspend; })` asks whether the type has it.
Follow it with a `static_assert` on the whole signature, as `clkevt_vtable()`
does in `clock_event_device.hpp`: otherwise a method whose return type drifted
counts as absent, and nobody is told.

### Policy

A decision the algorithm leaves open, given as a type. Hold it as
`[[no_unique_address]]`, so a policy with no state takes no bytes.

```cpp
struct NoTrace {
    static constexpr auto on_take(u32) -> void {}
};

template <typename T>
concept TracePolicy = requires(T &trace, u32 const id) { trace.on_take(id); };

template <TracePolicy Trace = NoTrace>
class SlotPool {
  public:
    explicit SlotPool(Trace trace = {}) : m_trace(trace) {}

    auto take() -> u32 {
        auto const id = m_next++;
        m_trace.on_take(id);
        return id;
    }

  private:
    u32 m_next = 0;
    [[no_unique_address]]
    Trace m_trace;
};

static_assert(sizeof(SlotPool<>) == sizeof(u32));
```

- Fits when the choice is fixed by who uses it, and the call is hot.
- Name the "nothing" policy and give it a type (`NoDeposits`, `NoTrace`), not a
  null pointer that each step tests.
- Each policy emits the whole class again. Past two or three, see
  [thin template](#thin-template). ustl's intrusive algorithms are settled the
  other way, as function pointers, for this reason.
- A policy chosen by the argument's type can be found by overload, as
  `lockdep_policy(ChainLock *, OptionTag<IrqSave> *)` is. It lets a lock bring
  its policy from its own header.

### Mixin

The same members for unrelated types. Take `this auto &self` first. CRTP is for
the five cases in [cpp26.md](cpp26.md#crtp-or-an-explicit-object-parameter). Any
new base class is the user's decision, so offer a free function over a concept
beside it.

### Thin template

Move everything that does not name `T` into one function that is not a template,
and leave the template to convert and call.

```cpp
struct RawPool {
    std::byte *storage;
    usize object_size;
    usize capacity;
    usize used;

    // In the .cpp: emitted once, whatever is allocated from it.
    auto take() -> std::byte *;
};

template <typename T>
class Pool {
  public:
    [[nodiscard]]
    auto take() -> T * {
        auto *const raw = m_raw.take();
        return raw == nullptr ? nullptr : std::construct_at(reinterpret_cast<T *>(raw));
    }

  private:
    RawPool m_raw;
};
```

Fits when `./ours perf code-size` shows the copies. `MemCache` under
`ObjectCache<T>` is this. Does not fit a body of five lines, or one where
knowing `T` is what makes it fast.

### Constant argument

A template parameter that is a value:

| Value                       | Gives                                  | In the tree     |
|-----------------------------|----------------------------------------|-----------------|
| a string literal            | a name that is part of the type        | `LogDomain<"kshell">`, `FixedString` fields |
| a member pointer            | the way from a member to its object    | `VtablePacker`  |
| an option (`auto Option`)   | the policy of a guard                  | `basic_lock_policy.hpp` |
| a hash of the name          | an identifier no one assigns by hand   | `svc_coro::Symbol` |

Check the value in its `consteval` constructor, as `DomainName` does. For an
identifier from a hash, also check that a set of them has no duplicate.

## Which code runs is known at run time

### Variant

`ustl::Variant` holds one of a closed list, without allocating. Visit it with an
overload set, and a kind without an arm does not compile.

```cpp
template <typename... Arms>
struct Overloaded: Arms... {
    using Arms::operator()...;
};

struct Mapped {
    u64 frame;
};
struct Swapped {
    u32 slot;
};
struct Absent {};

using Entry = ustl::Variant<Absent, Mapped, Swapped>;

auto describe(Entry const &entry) -> u64 {
    return std::visit(Overloaded{
                          [](Absent) -> u64 { return 0; },
                          [](Mapped const &mapped) -> u64 { return mapped.frame; },
                          [](Swapped const &swapped) -> u64 { return swapped.slot; },
                      },
                      entry);
}
```

- Fits when the kinds carry different data. It replaces an enum beside a union,
  and a struct where "only valid if kind is X" is a comment.
- Does not fit when the kinds have the same data (an enum), when others add
  kinds (`Dyn`), or in an array where one large kind sets the size of all.
- `Overloaded` is in `svc_coro/contract.hpp`. Move it to `ustl` with the second
  user, and do not write a third.

### Erased interface

`ustl::Dyn<Method<...>...>` calls any type that has the methods, with the table
beside the reference and nothing in the object (`system/lib/loop`). `virtual`
puts the table in the object, and needs a base.

| Need                                             | Use                       |
|--------------------------------------------------|---------------------------|
| the object is owned and found through the interface | `virtual` (ask first)  |
| a borrowed view of a type that already exists    | `ustl::Dyn`               |
| one method                                       | [callback](#callback)     |

All three are one indirect call, and the compiler does not inline through it.

### Ops table

A `constexpr` struct of function pointers, one object for each driver, kept in
read-only memory. Build it from the driver's methods with a `consteval`
function, not by hand: see [the driver family](combinations.md#driver-family).

### Callback

| The callee                                      | The parameter              |
|-------------------------------------------------|----------------------------|
| a template in a header, hot                     | `std::invocable<Args...> auto &&` |
| in a `.cpp`, or virtual; calls it before it returns | `ustl::function::Function<...> const &` |
| keeps it after it returns                       | `ustl::function::Function<...>` by value |
| assembly, C ABI, or a fixed kernel entry        | function pointer and `void *` |

`Function` holds 24 bytes: a lambda may capture three references, and a fourth
does not compile. Capture one struct then. A callee that keeps it must not be
given a lambda that captures by reference.

`std::function_ref` is not in this compiler.

## Complete, or known before run time

### Checked table

A `constexpr` array, and a `consteval` function that proves it. The model is
`sorted_and_disjoint()` in `kernel/platform/pc/ioport.cpp`. See
[the complete table](combinations.md#complete-table) for one row for each
enumerator.

- Fits every table that code indexes, searches by halves, or assumes to be in
  the order of an enum.
- Make the message say what to do: "add a row for each ObjectType".
- With no table, a `consteval` function that switches over the enum without a
  `default` does the same: `-Wswitch` refuses the new enumerator
  (`is_object_type_registered()` in `dispatcher_dispatch.cpp`).

### Type list

A variadic alias is the one list; counting, lookup and dispatch are derived from
it. `object::DispatcherRegistry` is the model. Adding a type is one line, and
`validate_registry()` refuses one that is missing, is not a `Dispatcher`, or
brings a vtable. Walk a list with `template for`. The list needs only forward
declarations; the file that dispatches includes the types.

### Section registry

Each file puts an entry in a linker section, and one place walks it:
`GKTL_INIT_HOOK`, counters, console commands, CPU hotplug hooks. Fits when
entries must not know one another. No constructor runs, so it works before
start-up code does. The linker sets the order and cannot refuse a duplicate:
where that matters, use a type list. CRTP registration at static-init time
(`crtp-auto-registration`) is for host tools.

## Memory, bits and order

### Layout proof

```cpp
struct FaultReport {
    u64 address;
    u32 error;
    u32 thread;
};

static_assert(std::has_unique_object_representations_v<FaultReport>);
static_assert(sizeof(FaultReport) == 16 && offsetof(FaultReport, error) == 8);
```

The first line refuses padding, which would carry kernel stack bytes out. Use
`std::bit_cast` between two such types, never a `reinterpret_cast`. Do not use
`BitFields` for a format whose fields are whole integers.

### Packed atomic

Fields that must change together go in one word as a struct, and the atomic
holds the struct. No shifts, no masks, and the compiler proves that it is
lock-free.

```cpp
struct Turnstile {
    u32 epoch;
    u32 waiters;
};

static_assert(std::atomic<Turnstile>::is_always_lock_free);
static_assert(std::has_unique_object_representations_v<Turnstile>);

auto add_waiter(std::atomic<Turnstile> &word) -> u32 {
    auto seen = word.load(std::memory_order_relaxed);
    while (!word.compare_exchange_weak(seen, Turnstile{seen.epoch, seen.waiters + 1},
                                       std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
    return seen.epoch;
}
```

Without the second assertion, padding can make the exchange fail for ever. Does
not fit a counter on its own: `fetch_add` is one instruction.

### View

| The loop                                    | The view                       |
|---------------------------------------------|--------------------------------|
| keeps an index                              | `views::enumerate`             |
| walks two sequences                         | `views::zip`                   |
| compares with the one before                | `views::adjacent<2>`           |
| gathers a run of neighbours                 | `views::chunk_by`              |
| takes every Nth, or the first N             | `views::stride`, `views::take` |
| finds by a key in a sorted array            | `ranges::lower_bound(rows, key, {}, &Row::key)` |
| asks whether all, any or none               | `ranges::all_of`, `any_of`, `none_of` |

```cpp
auto count_runs(std::span<u64 const> const frames) -> usize {
    auto adjacent = [](u64 const left, u64 const right) -> bool {
        return left + PAGE_SIZE == right;
    };
    usize runs = 0;
    for (auto const run: frames | std::views::chunk_by(adjacent)) {
        runs += run.empty() ? 0 : 1;
    }
    return runs;
}
```

A view borrows its source: do not return one over a local. In a hot path, read
the disassembly once before settling on a pipeline.

## Left out on purpose

| Technique                              | Why not here                        |
|----------------------------------------|-------------------------------------|
| customisation by ADL, `tag_invoke`     | a name any header can take; use a member and a concept |
| expression templates                   | errors nobody can read, for arithmetic the kernel does not do |
| type-level computation where values do | a `consteval` function over an array is shorter and compiles faster |
| a `unique_ptr`-like type of your own   | [vocabulary.md](vocabulary.md) has the ownership types |
| `[[clang::consumable]]` typestate      | works, but needs `-Wconsumed`, which the build does not pass |
| a wrapper that holds a lock and its data | `TA_GUARDED` already ties them, and covers data under two locks |
| stateful or global policies            | the state then has no owner         |
