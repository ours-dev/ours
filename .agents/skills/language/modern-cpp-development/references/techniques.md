# Techniques by situation

Read this while shaping an interface, not after. Each technique answers one
question about a rule somebody can break, or gives zero-overhead structure
without virtual dispatch. Find the question in the index, read its entry, and
take the lightest technique that answers it.

What the compiler accepts is in [cpp26.md](cpp26.md). Object lifetime, ABI and
Clang static safety checks are in
[memory-abi-and-safety.md](memory-abi-and-safety.md). Atomics, memory ordering
and Thread Safety Analysis are in
[concurrency-and-locking.md](concurrency-and-locking.md). Techniques combined
in full examples are in [combinations.md](combinations.md). Every example here
compiles with the kernel's freestanding C++26 flags.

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
| A value needs a check before use, and is checked repeatedly | [checked value](#checked-value) |
| A literal format, name or spec must be valid at compile time | [consteval validator](#consteval-validator) |
| The call reads `f(x, true, false)`                    | [named choice](#named-choice) |
| Some argument types must be refused                   | [constraint](#constraint), `= delete("reason")` |
| A struct must be safe to copy out byte for byte       | [memory-abi-and-safety.md](memory-abi-and-safety.md#layout-proofs-and-padding) |

**A call is right only from somewhere, or only at some time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Only class Y may make or call this                    | [passkey](#passkey)   |
| The caller must hold lock L                           | [concurrency-and-locking.md](concurrency-and-locking.md#clang-thread-safety-analysis) |
| The caller must be inside a read section, or have preemption off | [proof token](#proof-token) |
| `a()` must come before `b()`, and `b()` only once     | [typestate](#typestate) |
| Something must be undone on every way out             | [scope](#scope)       |
| Several steps, and a failure undoes the ones done     | [rollback](#scope)    |
| Every caller repeats the same protocol around its work | [with-function](#with-function) |
| A reference or view must not outlive its owner        | [memory-abi-and-safety.md](memory-abi-and-safety.md#clang-static-safety-toolchain) |

**Static polymorphism, mixins and compile-time architecture**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| The algorithm is one, the types are many              | [constraint and subsumption](#constraint-and-subsumption) |
| Multiple fallback overloads do not naturally subsume  | [priority tag](#priority-tag) |
| Some types can do more                                | [optional capability](#optional-capability) |
| One decision in the algorithm changes per user        | [policy](#policy)     |
| Unrelated classes share behaviour, static APIs, or operators with no vtable | [CRTP and hidden friends](#crtp-and-hidden-friends) |
| Several orthogonal capabilities compose onto one class | [stacked mixins and EBO](#stacked-mixins-and-ebo) |
| The template is emitted too many times                | [thin template](#thin-template) |
| The variation is a value: a name, member pointer, or config struct | [structural NTTP](#structural-nttp) |
| Walk every field of an aggregate without reflection   | [aggregate reflection-lite](#aggregate-reflection-lite) |

**Which code runs is known only at run time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| One of a closed set of kinds, each with its own data  | [variant](#variant)   |
| One of a closed set, same data                        | `enum class` + `switch` or [static dispatch table](#static-dispatch-table) |
| Any type that has these methods, zero heap allocation | [fat-pointer and SBO type erasure](#fat-pointer-and-sbo-type-erasure) |
| A driver family chosen at boot                        | [ops table](#ops-table) |
| The caller gives a synchronous or stored callback     | [callback and FunctionRef](#callback-and-functionref) |
| Flat state machine or interpreter loop with zero stack growth | [memory-abi-and-safety.md](memory-abi-and-safety.md#guaranteed-tail-call-dispatch) |

**Complete, or known before run time**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Every enumerator needs a row, sorted, no overlap      | [checked table](#checked-table) |
| A list of types drives dispatch                       | [type list](#type-list) |
| Entries come from files that do not know each other   | [section registry](#section-registry) |

**Lookup, intrusive layout, bits and views**

| The question                                          | Technique             |
|-------------------------------------------------------|-----------------------|
| Look up in a map/set without constructing a temporary key | [heterogeneous lookup](#heterogeneous-lookup) |
| Pack small flags into aligned pointer low bits        | [pointer tagging](#pointer-tagging) |
| An object sits in a list or tree and may not allocate | `ustl::collections::intrusive` |
| Hardware registers, raw memory, or ABI register passing | [memory-abi-and-safety.md](memory-abi-and-safety.md) |
| Atomics, fences, false sharing, or lock-free state    | [concurrency-and-locking.md](concurrency-and-locking.md) |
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
- When the type needs its own arithmetic or comparisons, wrap one private
  member in a class, default `operator<=>`, and inject symmetric operators with
  [hidden friends](#crtp-and-hidden-friends).

### Checked value

Check once, at the edge, and let the type say that it was checked. The only way
to get one is the factory that checks, so nothing behind it checks again.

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
    constexpr auto base() const noexcept -> u32 {
        return m_base;
    }

    [[nodiscard]]
    constexpr auto end() const noexcept -> u32 {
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

### Consteval validator

A `consteval` converting constructor validates a string literal, format string,
or configuration descriptor at compile time while keeping the call site looking
like an ordinary function call (the `std::format_string` idiom).

```cpp
class ValidName final {
  public:
    template <usize N>
    consteval ValidName(char const (&literal)[N]) : m_view(literal, N - 1) {
        if (m_view.empty() || m_view.size() > 16) {
            invalid_name();
        }
        for (char const ch: m_view) {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) {
                invalid_name();
            }
        }
    }

    [[nodiscard]]
    constexpr auto view() const noexcept -> std::string_view {
        return m_view;
    }

  private:
    // Non-constexpr function: calling it inside a consteval constructor fails
    // compilation with a diagnostic naming this function.
    static auto invalid_name() -> void;

    std::string_view m_view;
};

auto register_channel(ValidName name) -> void;
```

- `register_channel("irq_timer")` compiles with zero runtime validation cost.
- `register_channel("Bad Name!")` and `register_channel(runtime_str)` fail to
  compile.
- Fits: log domains, command names, format strings, static kernel object names.
- Does not fit: input arriving at run time (use
  [checked value](#checked-value)).

### Named choice

An `enum class : bool` or an options mask in place of a `bool` parameter. The
call then says `Masked::Yes`, and two such arguments cannot be swapped. A pair
of functions is better still when callers always pass a literal.

Leave a `bool` alone when it is the value being stored: `set_present(bool)`.

## A call is right only from somewhere

### Passkey

`friend class Y` opens every private member to `Y`. A passkey (the
Attorney-Client pattern compressed with C++26 variadic `friend`) opens one
specific function: only the named owners can construct the key.

```cpp
template <typename... Owners>
class Key final {
  private:
    friend Owners...;

    // Not defaulted in the class: an aggregate could be built by anybody with {}.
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
  (`TickBroadcast`'s comment says "only `for_device()` makes groups"), or one
  setter in a class that would otherwise befriend three others.
- Does not fit: two classes that are one mechanism in two parts. `friend` says
  that honestly.
- Costs zero bytes and zero instructions once inlined. Nothing in the tree uses
  it yet, so propose it with the site.

### Proof token

A parameter the function never reads, whose type exists only while the needed
condition holds. `irq::Domain::find_line()` takes an `IrqRcuReadGuard const &`.
Close two holes at the signature: refuse a temporary guard, and tie the result
to the guard's lifetime.

```cpp
class ReadGuard;
class Line;

[[nodiscard]]
auto find_line(u32 id, ReadGuard const &guard [[clang::lifetimebound]]) -> Line *;
auto find_line(u32 id, ReadGuard const &&guard) -> Line * = delete ("name the guard");
```

- Note on `Result<Line *, Status>`: `[[clang::lifetimebound]]` follows a direct
  pointer or a `Result` returned whole, but cannot be placed on
  `Result::unwrap()` to trace back to `guard` — it would bind the unwrapped
  pointer to the temporary `Result` itself, causing false positives even on
  valid calls. Prefer [with-function](#with-function) when callers only need
  one operation inside the read section.
- Fits: a context with no lock object to annotate: an RCU read section,
  interrupts off, preemption off, "pinned on this CPU".
- Does not fit: an ordinary lock. `TA_REQUIRES` names *which* lock, which a
  token type cannot distinguish across two instances of the same lock type.

### Typestate

One type per state. A transition consumes its object with `&&` and returns the
next state, so an operation that is illegal in a state does not exist on it.

```cpp
class SealedRun;

class [[nodiscard]] OpenRun final {
  public:
    OpenRun() = default;
    OpenRun(OpenRun &&) noexcept = default;

    auto append(u64 const page) -> void {
        m_sum += page;
    }

    [[clang::reinitializes]]
    auto reset() noexcept -> void {
        m_sum = 0;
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

- Fits when all three hold: one owner at a time, steps move one way, and the
  state is known at compile time. Builders, a transfer filled then drained, a
  device probe sequence, a request answered once.
- Does not fit an object shared across CPUs: a `Thread`'s state changes under a
  lock from another CPU. That stays an `enum class`, one owner, and a states
  table.
- Clang-tidy's `bugprone-use-after-move` (enabled in `.clang-tidy`) catches a
  second use after `std::move(run).seal()`. Marking `reset()` with
  `[[clang::reinitializes]]` tells the checker when reuse is intentionally safe.

### Scope

What must be undone is an object whose destructor does it. Three shapes:

| Shape                                   | Use                                |
|-----------------------------------------|------------------------------------|
| a guard type                            | the pair has a name: `AutoPreemptDisabler` |
| `auto undo = gktl::defer([&] {...})`    | the undo is local to one function  |
| the same, then `undo.cancel()`          | rollback: cancelled on success     |

A batch that flushes on the way out is the same idea (`TlbShootdownBatch`).
Members are destroyed last first, so declaration order is reverse undo order.
Mark guard constructors `[[nodiscard("...")]]`: an unnamed guard destroys
itself on the same semicolon. Locks always use `lockdep::Guard`.

### With-function

One function takes the protection, finds the object, maps the failure, and runs
the caller's work: `irq::with_line(domain, id, [&](Line &line) {...})`.

- Fits when three or more callers repeat lock, look up, check, act.
- Does not fit when the caller must hold two objects at once or retain a
  borrow across unrelated steps. Return a guard then.

## Static polymorphism and compile-time architecture

### Constraint and subsumption

A `concept` names a semantic contract, not one syntactic expression:
`TableDeposits` names four operations and its comment says what each promises.

When two constrained overloads match, the compiler ranks them by **concept
subsumption** — normalizing each constraint into conjunctions (`&&`) and
disjunctions (`||`) of atomic constraints:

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

- `StoppableClock` wins only because it *names* `Clock<T>` in its definition.
  Two `constexpr bool` variables, or the same `requires`-expression typed out
  twice, are distinct atomic constraints and cause an ambiguity error.
- Pin model conformance next to the implementing class:
  `static_assert(Clock<Hpet>);`. A broken signature then reports on `Hpet`, not
  inside an unrelated template caller.
- One user is not a concept. A concrete type is clearer.

### Priority tag

When an algorithm tries several customization tiers in order (e.g. fast member
method -> specialized trait -> generic fallback) and the constraints are
orthogonal rather than subsuming one another, rank them explicitly with an
inheriting priority tag:

```cpp
template <usize Level>
struct PriorityTag: PriorityTag<Level - 1> {};

template <>
struct PriorityTag<0> {};

template <typename T>
    requires requires(T const &value) { value.fast_hash(); }
constexpr auto hash_impl(T const &value, PriorityTag<2>) -> u64 {
    return value.fast_hash();
}

template <typename T>
    requires std::is_integral_v<T>
constexpr auto hash_impl(T const &value, PriorityTag<1>) -> u64 {
    return static_cast<u64>(value) * 0x9e3779b97f4a7c15ull;
}

template <typename T>
constexpr auto hash_impl(T const &, PriorityTag<0>) -> u64 {
    return 0;
}

template <typename T>
constexpr auto compute_hash(T const &value) -> u64 {
    return hash_impl(value, PriorityTag<2>{});
}
```

- Prefer `if constexpr` inside a single function when all tiers live in one
  place. Use `PriorityTag` when external overloads or distinct return types
  make `if constexpr` noisy.

### Optional capability

`if constexpr (requires { &Driver::suspend; })` asks whether a type offers an
optional hook. Always follow it with a `static_assert` on the full signature,
as `clkevt_vtable()` does in `clock_event_device.hpp`: otherwise a hook whose
return type or parameter list drifted silently counts as absent.

### CRTP and hidden friends

**CRTP (Curiously Recurring Template Pattern)** passes the derived class as a
template argument to its own base (`class Derived : public Base<Derived>`).
Before choosing CRTP, check
[cpp26.md](cpp26.md#crtp-or-an-explicit-object-parameter): if the base only
calls member functions on `self`, use `this auto &&self` without a template
parameter.

CRTP remains the right tool when the base needs `Derived` as a type (static
factories, `ustl::RefCounted<T, Policy>`, per-derived static storage,
base-pointer callbacks) or when injecting non-member operators with the
**Barton-Nackman trick (Hidden Friends)**:

```cpp
template <typename Derived>
struct StrongArithmetic {
    // Hidden friends: defined inline inside the class template. They are
    // invisible to ordinary unqualified lookup and found ONLY via ADL on
    // Derived -- keeping overload sets small and compile times fast.
    friend constexpr auto operator+(Derived const lhs, Derived const rhs) noexcept -> Derived {
        return Derived{lhs.raw() + rhs.raw()};
    }

    friend constexpr auto operator-(Derived const lhs, Derived const rhs) noexcept -> Derived {
        return Derived{lhs.raw() - rhs.raw()};
    }

    friend constexpr auto operator==(Derived const lhs, Derived const rhs) noexcept -> bool {
        return lhs.raw() == rhs.raw();
    }

    friend constexpr auto operator<=>(Derived const lhs, Derived const rhs) noexcept {
        return lhs.raw() <=> rhs.raw();
    }
};

class PageCount final: public StrongArithmetic<PageCount> {
  public:
    explicit constexpr PageCount(u64 const count) : m_count(count) {}

    [[nodiscard]]
    constexpr auto raw() const noexcept -> u64 {
        return m_count;
    }

  private:
    u64 m_count;
};

static_assert(sizeof(PageCount) == sizeof(u64));
static_assert((PageCount{3} + PageCount{5}) == PageCount{8});
```

Why hidden friends beat free function templates:
- They do not pollute the enclosing namespace or slow down every unrelated
  `a + b` overload resolution in the translation unit.
- Because the friend is a non-template function instantiated for `Derived`,
  implicit conversions work symmetrically on both left and right operands.
- Remember the standing rule in [conventions.md](conventions.md#classes): ask
  the user before introducing a *new* base class hierarchy; offer composition
  or a concept-constrained free function alongside it.

### Stacked mixins and EBO

Independent capabilities (e.g. reference counting, bitmask ops, intrusive node
linkage) can be composed either by **Empty Base Optimization (EBO)** or by
`[[no_unique_address]]` members.

- Prefer `[[no_unique_address]]` composition for policies and allocators (no
  inheritance needed, zero bytes when empty).
- When stacking multiple empty bases (mixin layers), make each mixin a distinct
  type (or parameterize it by `Derived` via CRTP) so two empty subobjects of
  the same type never collide and force padding bytes.
- Never `memcpy` or `memset` over `sizeof(Member)` of a `[[no_unique_address]]`
  member; see the tail-padding trap in
  [memory-abi-and-safety.md](memory-abi-and-safety.md).

### Policy

A decision the algorithm leaves open, passed as a type or a `std::cw<Option>`
constant. Hold stateful-or-empty policies with `[[no_unique_address]]` so a
stateless policy costs zero bytes.

```cpp
struct NoTrace {
    static constexpr auto on_take(u32) noexcept -> void {}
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

- Fits when the choice is fixed per call site and the path is hot.
- Name the "nothing" policy explicitly (`NoDeposits`, `NoTrace`) rather than
  testing a nullable pointer on every call.
- Each distinct policy emits another instantiation of the whole class. Past two
  or three policies, move the type-independent body into a
  [thin template](#thin-template). `ustl`'s intrusive algorithms pass a struct
  of function pointers instead for this reason.
- A policy keyed by lock type can be discovered by overload, as
  `lockdep_policy(ChainLock *, OptionTag<IrqSave> *)` does, letting each lock
  keep its policy in its own header.

### Thin template

Move everything that does not depend on `T` into one non-template core in a
`.cpp` file, and leave the header template as a thin type-checking wrapper.

```cpp
struct RawPool {
    std::byte *storage;
    usize object_size;
    usize capacity;
    usize used;

    // Defined once in a .cpp file regardless of how many T instantiate Pool<T>.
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

Fits when `./ours perf code-size` shows duplicate instantiations (`MemCache`
under `ObjectCache<T>`). Does not fit a 5-line body or one where knowing `T` at
compile time enables vectorisation or constant folding.

### Structural NTTP

A **structural type** (all public non-mutable data members, each itself
structural) can be passed directly as a non-type template parameter (`template
<auto Config>`), turning compile-time strings, register descriptors, or member
pointers into part of the type itself:

| Value                       | Gives                                  | In the tree     |
|-----------------------------|----------------------------------------|-----------------|
| `FixedString` literal       | a name baked into the type             | `LogDomain<"kshell">` |
| pointer-to-member (`&T::m`) | zero-overhead container-of projection  | `gktl::VtablePacker` |
| `std::cw<Option>` / `auto`  | compile-time guard or layout policy    | `basic_lock_policy.hpp` |
| `consteval` name hash       | collision-checked static identifier    | `svc_coro::Symbol` |

Validate constraints inside the structural type's `consteval` constructor. For
hashed identifiers, `static_assert` that the full table has no duplicate hash.

### Aggregate reflection-lite

Until `<meta>` arrives, C++26 `template for` over an aggregate struct gives
zero-macro compile-time field traversal for hashing, byte-order swapping,
diagnostics, or field-count assertions:

```cpp
struct PacketHeader {
    u32 magic;
    u16 version;
    u16 flags;
};

template <typename T>
    requires std::is_aggregate_v<T>
constexpr auto byteswap_fields(T value) noexcept -> T {
    template for (auto &field: value) {
        field = std::byteswap(field);
    }
    return value;
}
```

- Fits: flat aggregates (wire headers, telemetry records, register snapshots).
- Does not fit: classes with private members, base classes, or bit-fields (the
  latter cannot be bound by non-`const` reference).

## Which code runs is known only at run time

### Variant

`ustl::Variant` holds one of a closed set of alternatives inline without heap
allocation. Visit it with `Overloaded` so adding a new alternative fails to
compile wherever an arm is missing:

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

- Fits when alternatives carry distinct payloads: replaces an `enum` + `union`
  pair and comments saying "only valid when kind is X".
- Does not fit when all kinds share identical data (`enum class`), when
  external modules add kinds (`ustl::Dyn` or `virtual`), or in dense arrays
  where one oversized alternative inflates every element.
- `Overloaded` currently lives in `svc_coro/contract.hpp`. Move it to `ustl` on
  its second user; do not write a third copy.

### Static dispatch table

When dispatching on a dense `enum class` across many handlers, a `constexpr`
array of function pointers indexed by `std::to_underlying(kind)` gives O(1)
dispatch with no vtable pointer in the object and no cascading branch tree.
Pair it with [checked table](#checked-table) so every enumerator has a non-null
handler. For hot loops or interpreters, combine with `[[clang::musttail]]` (see
[memory-abi-and-safety.md](memory-abi-and-safety.md#guaranteed-tail-call-dispatch)).

### Fat-pointer and SBO type erasure

Type erasure decouples an interface from inheritance by storing a **manual
vtable** (a `constexpr` struct of stateless lambda thunks) alongside the erased
state. Two layouts cover almost every kernel need:

1. **Non-owning fat pointer (`ustl::Dyn`, `FunctionRef`):** stores
   `{void *object, Vtable const *ops}` (2 registers, zero allocation, zero
   capture-size limit, borrowed lifetime).
1. **Small-Buffer Optimization (`ustl::function::Function`):** stores a fixed
   aligned inline buffer (`alignas(...) std::byte storage[N]`) + ops pointer
   for move/destroy/invoke. Rejects payloads larger than `N` at compile time so
   spin-lock paths can never silently hit the heap.

| Need                                                | Use                       |
|-----------------------------------------------------|---------------------------|
| Object is owned and reached through an open base    | `virtual` (ask first)     |
| Borrowed multi-method view of any conforming type   | `ustl::Dyn`               |
| Borrowed single-method synchronous callback         | `FunctionRef` (below)     |
| Owned callback stored past the call                 | `ustl::function::Function`|

All four pay one indirect call that the compiler normally cannot inline across
a `.cpp` boundary.

### Callback and FunctionRef

| The callee                                        | The parameter              |
|---------------------------------------------------|----------------------------|
| Template in a header, hot                         | `std::invocable<Args...> auto &&` |
| Out-of-line (`.cpp`) or virtual, synchronous only | `FunctionRef<R(Args...)>` (2 pointers, any capture size) |
| Stores the callback past return                   | `ustl::function::Function<R(Args...)>` by value |
| Assembly, C ABI, or fixed kernel entry            | function pointer and `void *` |

Until libc++ ships `std::function_ref`, a non-owning `FunctionRef` (Abseil's
`absl::FunctionRef` pattern) takes 25 lines and removes the need to squeeze
synchronous callbacks into `ustl::function::Function`'s 24-byte buffer:

```cpp
template <typename Sig>
class FunctionRef;

template <typename Ret, typename... Args>
class FunctionRef<Ret(Args...)> final {
  public:
    template <typename Fn>
        requires(!std::same_as<std::remove_cvref_t<Fn>, FunctionRef> &&
                 std::is_invocable_r_v<Ret, Fn &, Args...>)
    constexpr FunctionRef(Fn &&fn [[clang::lifetimebound]]) noexcept
        : m_obj(const_cast<void *>(static_cast<void const *>(std::addressof(fn)))),
          m_thunk([](void *const obj, Args... args) -> Ret {
              return std::invoke(*static_cast<std::remove_reference_t<Fn> *>(obj),
                                 std::forward<Args>(args)...);
          }) {}

    constexpr auto operator()(Args... args) const -> Ret {
        return m_thunk(m_obj, std::forward<Args>(args)...);
    }

  private:
    void *m_obj;
    auto (*m_thunk)(void *, Args...) -> Ret;
};
```

- Because `FunctionRef` is trivially copyable and 16 bytes, x86-64 passes it in
  two registers (`%rdi`, `%rsi`) with zero memory traffic.
- Never store a `FunctionRef` past the end of the call that received it.
- For `ustl::function::Function`, its 24-byte SBO fits 3 references; a 4th
  fails to compile. Never pass a by-reference lambda to a callee that stores a
  `Function`.

### Ops table

A `constexpr` struct of function pointers, one static object per driver in
`.rodata`. Synthesize it from the driver's methods with a `consteval` builder
rather than filling function pointers by hand: see
[the driver family](combinations.md#driver-family).

## Complete, or known before run time

### Checked table

A `constexpr` array plus a `consteval` proof in `static_assert`. The repo model
is `sorted_and_disjoint()` in `kernel/platform/pc/ioport.cpp`; see
[the complete table](combinations.md#complete-table) for enum-indexed tables.

- Fits every table indexed by an enum, binary-searched, or assumed disjoint.
- Write the `static_assert` message as an action:
  `"add a row for each ObjectType"`.
- For one value per enumerator with no table, a `consteval` `switch` without
  `default` lets `-Wswitch` reject any unhandled enumerator.

### Type list

A variadic alias is the single source of truth; counting, lookup and dispatch
derive from it (`object::DispatcherRegistry`). Adding a type is one line, and
`validate_registry()` checks invariants (completeness, no vtable, base check).
Walk the list with `template for` and index into it with `Types...[idx]`. The
list itself needs only forward declarations; only the dispatching `.cpp`
includes the full definitions.

### Section registry

Each translation unit places an entry in a dedicated linker section and one
loop walks `[__start, __stop)`: `GKTL_INIT_HOOK`, counters, console commands,
CPU hotplug hooks. Fits decoupled registration before constructors run. Because
the linker sets order and cannot reject duplicates, use a
[type list](#type-list) whenever order or uniqueness is an invariant.

## Lookup, intrusive layout, bits and views

### Heterogeneous lookup

Associative containers (`btree`, `intrusive::Set`) often look up by a borrowed
key (`std::string_view`, `VirtAddr`) rather than a full owning key (`Name`,
`VmMapping`). Adding `using is_transparent = void;` on the comparator lets
`find(sv)` compare directly without constructing or allocating a temporary key:

```cpp
struct NameLess {
    using is_transparent = void;

    [[nodiscard]]
    static constexpr auto operator()(std::string_view const lhs,
                                     std::string_view const rhs) noexcept -> bool {
        return lhs < rhs;
    }
};
```

Pair with `static operator()` (C++23) so the stateless comparator takes no
`this` argument.

### Pointer tagging

Aligned kernel pointers leave low bits guaranteed zero (e.g. 8-byte alignment
leaves 3 bits; page alignment leaves 12 bits). Packing small state flags into
those bits avoids widening hot node structs or adding a separate lock/atomic
word.

- Reuse `ustl::collections::intrusive::PointerPlusBits` instead of hand-rolling
  `uintptr_t` bitmasks.
- Always assert alignment (`static_assert(alignof(T) >= (1uz << TAG_BITS))`).
- Mask out the tag bits before dereferencing, and prefer `std::uintptr_t` round
  trips only inside the wrapper so callers never see a tagged pointer as `T *`.

### View

| The loop                                    | The view                       |
|---------------------------------------------|--------------------------------|
| keeps an index                              | `views::enumerate`, `views::indices` |
| walks two sequences                         | `views::zip`                   |
| compares adjacent neighbours                | `views::adjacent<2>`, `views::pairwise` |
| gathers a run of neighbours                 | `views::chunk_by`              |
| takes every Nth, or the first N             | `views::stride`, `views::take` |
| walks two ranges back to back               | `views::concat`                |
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

A view borrows its source: do not return one over a local. Deep `<ranges>`
pipelines also add compile time and can obscure codegen on hot paths; inspect
the disassembly (`llvm-objdump`) before committing a complex pipeline to a
scheduler or page-fault hot path.

## Left out on purpose

| Technique                              | Why not here                        |
|----------------------------------------|-------------------------------------|
| customisation by ADL, `tag_invoke`     | any header can hijack the name; use a member and a concept |
| expression templates                   | unreadable diagnostics for linear algebra this kernel does not do |
| type-level computation where values do | a `consteval` function over an array is shorter and compiles faster |
| a `unique_ptr`-like type of your own   | [vocabulary.md](vocabulary.md) already has `ustl::Box`, `Rc`, `Arc`, `Weak` |
| `[[clang::consumable]]` typestate      | works, but requires `-Wconsumed`, which the build does not pass |
| a wrapper holding both a lock and data | `TA_GUARDED` already binds them and handles multi-lock invariants |
| stateful or global policies            | the state loses its owner           |
| `std::any` / RTTI dynamic casts        | built with `-fno-rtti` and `-fno-exceptions`; use `Variant`, `Dyn`, or tagged dispatch |
