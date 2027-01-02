# Concurrency, memory ordering, and locking

Data races in C++ are undefined behavior: the optimizer is allowed to assume a
non-atomic read never changes concurrently, hoist loads out of loops, tear
stores, or invent reads. This reference covers the boundary between `volatile`
and atomics, memory-ordering discipline, lock-free layouts, and Clang's
`-Wthread-safety` analysis.

## `volatile` vs `std::atomic` and `std::atomic_ref`

`volatile` and `std::atomic` solve completely different problems:

| Need | Use | Why |
|------|-----|-----|
| Memory-mapped hardware registers (MMIO), DMA descriptors read/written by devices, or trap-frame slots modified outside C++ | `volatile` (through `arch/io/register_base.hpp`) | Prevents eliding, merging, or reordering accesses to side-effectful hardware addresses |
| Shared memory accessed concurrently by two CPUs or a CPU and an interrupt handler | `std::atomic<T>` or `std::atomic_ref<T>` with explicit `std::memory_order` | Defines atomicity and inter-CPU visibility in the C++ memory model without UB |
| Shared memory updated under a lock, read occasionally without taking the lock (counters, seqlock payloads) | `std::atomic<T>` / `std::atomic_ref<T>` with `relaxed` (or `acquire`/`release`) | Avoids C++ data-race UB while compiling to the same plain mov on x86-64 |

Rules to follow:
- **Never use `volatile` for inter-CPU synchronization.** `volatile` does not
  guarantee atomicity and emits no hardware memory barriers.
- **Avoid deprecated C++20 `volatile` compound operations** (`reg++`,
  `reg |= mask`): read into a local, modify, and write back explicitly.
- **`ktl::read_once` / `ktl::write_once` (`ktl/rwonce.hpp`)** uses `volatile`
  casts (Linux-style `READ_ONCE`). For new code accessing shared RAM between
  CPUs, prefer `std::atomic<T>` or `std::atomic_ref<T>(x).load(relaxed)`.
- **Clang 23 libc++ quirk:** `std::atomic_ref<T const>` currently fails to
  compile in `prebuilt/clang/llvm-23`'s `<atomic>` header (see
  [cpp26.md](cpp26.md#what-this-compiler-has)). Use non-const
  `std::atomic_ref<T>` until the toolchain updates.

## Memory ordering discipline

Name the exact pair of operations being synchronized before picking an ordering.
"Just use `seq_cst`" is a smell in kernel code: on weak architectures it adds
heavy barriers, on x86-64 it turns plain stores into `xchg` (`lock`), and worst
of all it hides which store is supposed to pair with which load.

| Ordering | Meaning | Typical kernel use |
|----------|---------|--------------------|
| `memory_order_relaxed` | Atomicity and per-variable modification order only; no cross-variable ordering | Monotonic counters, statistics, refcount increments (`fetch_add`), CAS failure order |
| `memory_order_release` | Prior writes become visible before this store | Publishing an initialized object pointer, unlocking, refcount decrement before destroy |
| `memory_order_acquire` | Subsequent reads see everything written before the paired `release` | Reading a published pointer, locking, observing a ready flag |
| `memory_order_acq_rel` | Both `acquire` and `release` on a read-modify-write | Lock-free CAS transitions, `fetch_sub` on a refcount whose zero branch runs the destructor |
| `memory_order_seq_cst` | Single total order across all `seq_cst` operations | Dekker/Peterson-style store-load mutual exclusion (rare: e.g. sleep/wake missed-wakeup protocols) |

- `std::memory_order_consume` was deprecated and removed in C++26. Use
  `memory_order_acquire` or the kernel's RCU primitives.
- For refcount release: `fetch_sub(1, memory_order_acq_rel)` (or
  `fetch_sub(1, memory_order_release)` followed by
  `atomic_thread_fence(memory_order_acquire)` *only* on the `prev == 1` destroy
  branch — avoids an acquire barrier on every non-final drop).

### `atomic_signal_fence` vs `atomic_thread_fence`

- **`std::atomic_signal_fence(order)`** is a **compiler-only barrier**: it emits
  zero CPU instructions and prevents compiler reordering only on the *same*
  CPU. Use it for synchronization between a thread and an interrupt/NMI handler
  on the same CPU, or per-CPU state accessed with preemption disabled.
- **`std::atomic_thread_fence(order)`** emits the required **hardware memory
  barrier** (in addition to compiler ordering) for cross-CPU visibility — e.g.
  the acquire fence on the final refcount drop, or seqlock reader/writer
  boundaries.

Never use `atomic_signal_fence` to synchronize two different CPUs.

## Lock-free layouts and patterns

### False-sharing prevention

Two independent atomics or per-CPU slots placed in the same 64-byte cache line
bounce that line across cores on every write. Separate hot contended fields
with `std::hardware_destructive_interference_size` (`<new>`):

```cpp
struct alignas(std::hardware_destructive_interference_size) PerCpuCounter {
    std::atomic<u64> count{0};
};
```

Combine with explicit padding under `-Wpadded` if the struct also sits in an
audited layout (`conventions.md`).

### Packed atomic and ABA generation counters

When two small fields must transition atomically together (an epoch + waiter
count, or a pointer/index + generation counter to prevent ABA on a lock-free
freelist), pack them into one trivially-copyable struct and pin both
lock-freedom and zero padding:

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

- **Why `has_unique_object_representations_v` is mandatory:** `compare_exchange`
  compares object representations bytewise. Any unnamed padding byte can hold
  arbitrary stack garbage and cause the CAS loop to fail forever.
- **Why `compare_exchange_weak` in a loop:** on LL/SC architectures (ARM64,
  RISC-V), `weak` avoids an inner retry loop inside a loop you already wrote.
  Use `compare_exchange_strong` only for single-shot non-looped attempts.
- **Why failure ordering is `relaxed`:** on failure you are about to retry and
  do not consume any published data yet; there is no need to pay for an
  acquire barrier on a failed attempt.
- Does not fit a standalone counter: `fetch_add` compiles to a single locked
  instruction with no retry loop.

### Seqlock snapshot sketch

When reads vastly outnumber writes and the payload is trivially copyable
(clocks, timekeeping snapshots), an even/odd sequence counter avoids taking a
lock on readers:

```cpp
struct ClockSnapshot {
    u64 base_ticks;
    u64 base_ns;
};

class SeqClock final {
  public:
    auto write(ClockSnapshot const next) noexcept -> void {
        auto const seq = m_seq.load(std::memory_order_relaxed);
        m_seq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        m_ticks.store(next.base_ticks, std::memory_order_relaxed);
        m_ns.store(next.base_ns, std::memory_order_relaxed);
        m_seq.store(seq + 2, std::memory_order_release);
    }

    [[nodiscard]]
    auto read() const noexcept -> ClockSnapshot {
        while (true) {
            auto const before = m_seq.load(std::memory_order_acquire);
            if ((before & 1u) != 0) {
                continue;
            }
            ClockSnapshot const snap{
                .base_ticks = m_ticks.load(std::memory_order_relaxed),
                .base_ns = m_ns.load(std::memory_order_relaxed),
            };
            std::atomic_thread_fence(std::memory_order_acquire);
            if (m_seq.load(std::memory_order_relaxed) == before) {
                return snap;
            }
        }
    }

  private:
    std::atomic<u64> m_seq{0};
    std::atomic<u64> m_ticks{0};
    std::atomic<u64> m_ns{0};
};
```

Notice that the payload fields themselves are `std::atomic<u64>` read/written
with `relaxed`: reading non-atomic fields concurrently with a writer is a C++
data race even if the reader later discards the torn result on sequence
mismatch.

## Clang Thread Safety Analysis

The build passes `-Wthread-safety` (`build/config/BUILD.gn`). Every lock and
lock-guarded member must be annotated with the canonical `TA_*` macros from
`system/public/ours/compiler.hpp`:

| Macro | Goes on | Meaning |
|-------|---------|---------|
| `TA_CAPABILITY("name")` | Lock class | Marks the type as a capability Clang tracks |
| `TA_SCOPED_CAPABILITY` | Guard class (`lockdep::Guard`) | Marks an RAII scope that acquires in ctor and releases in dtor |
| `TA_GUARDED(lock)` | Data member or static | Access requires holding `lock` (shared for reads, exclusive for writes) |
| `TA_REQUIRES(lock)` / `TA_REQUIRES_SHARED(lock)` | Function | Caller must already hold `lock` |
| `TA_ACQUIRE(lock)` / `TA_RELEASE(lock)` | Lock/unlock methods | Acquires or releases `lock` across the call |
| `TA_TRY_ACQUIRE(true, lock)` | Try-lock methods | Acquires `lock` when returning `true` |
| `TA_EXCLUDES(lock)` | Function | Caller must *not* hold `lock` (prevents self-deadlock) |
| `TA_ASSERT(lock)` | Runtime assert helper | Tells TSA `lock` is known held past this point |
| `TA_RETURN_CAPABILITY(lock)` | Lock accessor (`lock()`) | Maps `obj.lock()` to `obj.m_lock` for external `TA_REQUIRES(obj.lock())` |
| `TA_NO_THREAD_SAFETY_ANALYSIS` | Escape hatch | Disables TSA on one function; always add a comment stating the invariant |

### Two Clang TSA features to know

1. **Guarding a pointee (`__attribute__((pt_guarded_by(lock)))`):**
   `TA_GUARDED(m_lock)` on `Node *m_head` guards the pointer value `m_head`
   itself, **not** `*m_head`. Clang 23 supports `pt_guarded_by(m_lock)` to
   require holding `m_lock` whenever `*m_head` is dereferenced (not yet wrapped
   as a `TA_PT_GUARDED` macro in `compiler.hpp` — propose adding it when a
   pointer-to-shared-buffer pattern needs it).
1. **Negative capabilities (`-Wthread-safety-negative`):** `TA_EXCLUDES(m_lock)`
   only checks immediate callers; if `f()` calls `g()` which acquires `m_lock`,
   `f()` is not checked unless `f()` also repeats `TA_EXCLUDES(m_lock)`.
   `-Wthread-safety-negative` enforces `TA_REQUIRES(!m_lock)` transitively
   across call graphs (opt-in flag; not yet turned on globally in `BUILD.gn`).
1. **Lock ordering:** `TA_ACQUIRED_BEFORE` and `TA_ACQUIRED_AFTER` are
   **unimplemented in Clang** (documentation only). Runtime cycle detection in
   `system/lib/lockdep` through `lockdep::Guard` is what enforces lock order.

### Explicit object parameters with TSA

When using `this auto &self`, place `TA_REQUIRES(self.m_lock)` **before** the
function declaration (see
[cpp26.md](cpp26.md#explicit-object-parameters-and-locks)).

### Known TSA blind spots

Do not assume a clean `-Wthread-safety` build proves race-freedom. Clang TSA
silently misses:

- **Pointer aliasing:** `auto *alias = &m_guarded;` escapes TSA checking on
  subsequent reads/writes through `alias`.
- **Lambdas capturing `this`:** a lambda body does not inherit the enclosing
  function's held locks unless annotated or given a direct reference under the
  guard; check captured accesses carefully.
- **Type-erased and indirect calls:** callbacks invoked through function
  pointers, `FunctionRef`, or `ustl::Dyn` cannot carry `TA_REQUIRES` on the
  erased signature.
- **Unguarded globals / stateless-class statics:** keep the lock and the state
  it guards as members of the same owning class (principle 2 of `SKILL.md`).
- **Constructor and destructor bodies:** TSA does not verify guarded member
  access inside constructors or destructors; ensure an object is neither
  published before construction finishes nor still reachable when destroyed.
