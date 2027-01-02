# Memory, ABI, and Clang static safety

A freestanding C++26 microkernel operates at the boundary where raw bytes,
hardware buffers, calling conventions, and optimizer assumptions meet. Most
silent miscompilations and subtle kernel bugs live here rather than in syntax.
This reference collects the freestanding object-lifetime rules, runtime
landmines, ABI register-passing techniques, and Clang 23 safety analyses used
in modern systems C++.

## Object lifetime and strict aliasing

In C++, casting a `void *` or `std::byte *` to `T *` does **not** begin the
lifetime of a `T`. Reading or writing through a pointer to storage where no `T`
has been created is undefined behavior under strict aliasing and object
lifetime rules — even if the bytes already match `T`'s layout.

### Choose the right raw-memory operation

| Situation                                                     | Right primitive                               | Never write |
|---------------------------------------------------------------|-----------------------------------------------|-------------|
| Physical memory, DMA ring, boot handoff, or IPC buffer already holding `T`'s bytes | `ustl::mem::start_lifetime_as<T>` or `start_lifetime_as_array<T>` (`ustl/mem/lifetime.hpp`) | bare `reinterpret_cast<T *>` |
| Reinterpret the bits of an existing value as another type of the same size | `std::bit_cast<To>(from)` (`<bit>`)           | `reinterpret_cast` or `union` type punning |
| Construct a brand-new object in raw uninitialized storage     | `std::construct_at(ptr, args...)` / placement `new` | writing fields through a cast pointer |
| Reuse storage at the same address for a new object with `const` or reference members (or a different type) | `std::construct_at` + `std::launder(ptr)`     | reusing the old typed pointer without `std::launder` |
| Check which `union` member is active during `constexpr` evaluation | `std::is_within_lifetime(&u.member)` (`<type_traits>`) | reading an inactive member |
| Check or promise pointer alignment on a hot loop              | `std::is_sufficiently_aligned<N>(ptr)` + `std::assume_aligned<N>(ptr)` | unverified alignment casts |

### Implicit-lifetime types

`ustl::mem::start_lifetime_as<T>` requires an **implicit-lifetime type**
(`std::is_implicit_lifetime_v<T>`, verified in Clang 23): a scalar, an array,
an aggregate, or a class with **at least one trivial eligible constructor and a
trivial, non-deleted destructor**.

Watch the subtle rule: a class with a user-declared default constructor
(`struct S { S(); int x; };`) is **still** implicit-lifetime because its
implicit copy constructor and destructor are trivial! Only deleting or defining
a non-trivial destructor (or making every constructor non-trivial) disqualifies
it. Always assert what you mean:

```cpp
struct DmaDescriptor {
    u64 addr;
    u32 len;
    u32 flags;
};

static_assert(std::is_implicit_lifetime_v<DmaDescriptor>);
static_assert(std::has_unique_object_representations_v<DmaDescriptor>);
static_assert(sizeof(DmaDescriptor) == 16 && offsetof(DmaDescriptor, flags) == 12);
```

### Layout proofs and padding

Any struct crossing a trust boundary (user space, DMA, firmware, assembly, or
wire format) needs two compile-time proofs:

1. **`std::has_unique_object_representations_v<T>`:** proves there are no
   padding holes that could leak uninitialized kernel stack bytes or break
   bytewise equality and `compare_exchange`.
1. **`sizeof` and `offsetof` assertions:** pin the ABI against unintended field
   reordering.

For normal kernel classes whose layout matters, write padding explicitly and
wrap the class in `#pragma clang diagnostic error "-Wpadded"` (see
[conventions.md](conventions.md#classes)). Do not use `ustl::BitFields` when
every field is already a whole integer.

### `[[no_unique_address]]` tail-padding trap

`[[no_unique_address]]` allows an enclosing class to place subsequent members
inside the **tail padding** of a member subobject (just as EBO does for base
classes). Because of this:

- **Never** `memcpy` or `memset` `sizeof(Sub)` bytes directly into or out of a
  `[[no_unique_address]]` member (or a potentially-overlapping base class) —
  even if `std::is_trivially_copyable_v<Sub>` is `true`! Those trailing padding
  bytes may belong to the next member of the enclosing struct.
- Use normal copy/move assignment on the subobject, or `std::bit_cast` on a
  complete non-overlapping value, so the compiler copies only the value
  representation.

## Freestanding C++ runtime landmines

The kernel builds with `-ffreestanding -fno-exceptions -fno-rtti` and links no
C++ exception or full Itanium runtime. Watch these four traps:

1. **Function-local non-constant `static` variables:** Clang emits calls to
   `__cxa_guard_acquire` and `__cxa_guard_release` for thread-safe one-time
   initialization, which the kernel does not link (`job_dispatcher.cpp:18`).
   Use `constinit` for compile-time-initialized statics, or `ustl::LazyInit`
   initialized explicitly during boot.
1. **Global or `static` objects with non-trivial destructors:** Clang registers
   them with `__cxa_atexit`, which is meaningless in a kernel that never exits.
   Mark immortal globals `[[clang::no_destroy]]` (used in
   `system/lib/launch/include/launch/process_launcher.hpp`) or hold them in
   `ustl::LazyInit`.
1. **Allocation failure without exceptions:** `new (alloc_flags) T(...)`
   returns `nullptr` on failure rather than throwing `std::bad_alloc`. Always
   check the pointer, and use `try_*` container methods with explicit `Gaf`
   flags (`mm::ALLOC_ATOMIC` when holding a spin lock).
1. **C++26 erroneous behavior on uninitialized locals (`[[indeterminate]]`):**
   Uninitialized stack variables are no longer silent UB under C++26; compilers
   and hardening passes may zero-initialize them. That is a win for normal
   locals, and for large stack scratch buffers that are immediately overwritten
   (e.g. a 512-byte copy buffer), opt out explicitly with `[[indeterminate]]`:

   ```cpp
   u8 bounce[512] [[indeterminate]];
   ```

## ABI and register passing

### Why small vocabulary types spill to memory

Under the Itanium C++ ABI, a class type is passed and returned indirectly
through a hidden caller-allocated stack pointer (`sret` in `%rdi` on x86-64)
whenever it is **non-trivial for the purposes of calls** — meaning any of its
copy constructor, move constructor, or destructor is non-trivial, or all copy
and move constructors are deleted.

Even an 8-byte `ustl::Result<u32, Status>` or `ustl::Box<Node>` suffers this
spill if its destructor is user-provided (`docs/repairs/261003/ustl.md`). Two
complementary mechanisms solve both halves of the problem:

1. **Conditionally trivial special members (C++20 P0848):** for sum types like
   `ustl::Result<T, E>` and `ustl::Option<T>`, constrain the `= default`
   destructor/copy/move on `std::is_trivially_*_v` of the payloads (see
   [cpp26.md](cpp26.md#conditionally-trivial-special-members-p0848)). Whenever
   `T` and `E` are trivial (integers, enums, pointers, `Status`), the wrapper
   becomes trivially copyable and returns in `%rax`/`%rdx` automatically.
1. **`[[clang::trivial_abi]]` for non-trivial handles:** types like
   `ustl::Box<T>`, `ustl::Rc<T>`, `ustl::Arc<T>`, or `Result<Box<T>, Status>`
   genuinely need a non-trivial destructor, so P0848 cannot make them trivial.
   Annotating the class `[[clang::trivial_abi]]` tells Clang that moving or
   returning the object across a call boundary is just moving its bytes in
   registers, and shifts parameter destruction responsibility to the callee:

   ```cpp
   template <typename T>
   class [[clang::trivial_abi]] Handle final {
     public:
       explicit Handle(T *ptr) noexcept : m_ptr(ptr) {}
       Handle(Handle &&other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr)) {}
       ~Handle() {
           if (m_ptr != nullptr) {
               release(m_ptr);
           }
       }

       Handle(Handle const &) = delete ("unique handle");
       auto operator=(Handle const &) -> Handle & = delete ("unique handle");

     private:
       T *m_ptr;
   };
   ```

**When NOT to use `[[clang::trivial_abi]]`:**
- Never put it on a type whose **address identity** matters across a call
  (intrusive list nodes, locks, guards holding pointers into `this`, or
  self-referential buffers).
- Remember that callee-side destruction changes destruction order for by-value
  parameters: a `[[clang::trivial_abi]]` parameter is destroyed when the callee
  returns rather than at the end of the caller's full-expression.
- Always confirm register passing with `llvm-objdump` on a `[[gnu::noinline]]`
  probe (principle 6 of `SKILL.md`).

### Guaranteed tail-call dispatch

`[[clang::musttail]]` (verified in Clang 23) guarantees that a `return`
statement compiles to a jump instruction rather than a `call`, keeping stack
depth strictly O(1) across arbitrarily long chains of dispatch steps:

```cpp
struct DispatchState;
using StepFn = auto (*)(DispatchState &, u8 const *pc) -> Status;

struct DispatchState {
    StepFn const *table;
    u64 acc;
};

auto op_add(DispatchState &state, u8 const *pc) -> Status {
    state.acc += pc[0];
    StepFn const next = state.table[pc[1]];
    [[clang::musttail]] return next(state, pc + 2);
}
```

- Fits: syscall/IPC dispatch pipelines, bytecode or ACPI/AML interpreters,
  continuation-passing state machines where recursion would risk kernel stack
  overflow (`-Wframe-larger-than=6144`).
- Hard preconditions (the compiler refuses the attribute if any fails): both
  functions must share calling convention and return type, the call must be the
  final action in `return`, and no local variables with non-trivial destructors
  may still be alive at the `return`.

### Compile-time and binary-size hygiene

- **`[[clang::preferred_name(Alias)]]`:** annotate a class template with its
  common specialization alias so Clang diagnostics print `ktl::Result<u64>`
  instead of verbose underlying template expansions.
- **Keep headers lean:** prefer [thin templates](techniques.md#thin-template)
  over giant header templates; use `extern template` when a heavy template is
  instantiated for a small fixed set of types across many `.cpp` files.
- **Verify code size:** run `./ours perf code-size` and inspect hot functions
  with `prebuilt/clang/llvm-23/bin/llvm-objdump -d`.

## Clang static safety toolchain

Modern Clang (including this tree's `prebuilt/clang/llvm-23`) provides a
layered static safety suite that catches lifetime, aliasing, and bounds bugs at
compile time with zero runtime cost.

| Mechanism | What it catches | Status in this repo |
|-----------|-----------------|---------------------|
| `[[clang::lifetimebound]]` | Returning or binding a pointer/view into a temporary or local parameter/object | Active under `-Wall` (`-Wreturn-stack-address`, `-Wdangling`); already used in `system/app/` |
| `[[clang::lifetime_capture_by_this]]` | Passing a temporary to a setter or constructor that stores a reference/pointer to it inside `this` (replaces deprecated `lifetime_capture_by(this)`) | Active under `-Wall` |
| `[[clang::noescape]]` | Promises a pointer/callback parameter does not outlive the call; enables stack promotion and sharper alias analysis | Active in Clang 23 |
| `[[clang::reinitializes]]` | Tells `bugprone-use-after-move` that `reset()`/`clear()` restores a moved-from object to a valid state | Active with `.clang-tidy` |
| `[[gsl::Owner]]` / `[[gsl::Pointer]]` | Teaches Clang which custom types own storage (`ktl::Vec`, `ustl::Box`) and which borrow views (`ustl::views::Span`, iterators) | Supported in Clang 23; pair with `-Wlifetime-safety` |
| `-Wlifetime-safety` | CFG-based intra-procedural borrow checking across statements and branches (catches `int *p = &x; return p;` and `Span s(local_vec); return s;`) | Verified in `prebuilt/clang/llvm-23`; not yet enabled globally in `BUILD.gn` |
| `-Wunsafe-buffer-usage` / `[[clang::unsafe_buffer_usage]]` | Flags raw pointer arithmetic and unsafe pointer+length APIs during incremental migration to `std::span` | Supported in Clang 23; opt-in per module |
| `_LIBCPP_HARDENING_MODE_*` | Bounds/precondition traps inside `std::span`, `std::array`, `std::string_view` | Currently `_NONE` in `build/config/clang/include/__config_site`; candidate for debug builds |

### Annotating borrowing APIs cleanly

```cpp
class SymbolTable final {
  public:
    // Caller must not pass a temporary buffer: SymbolTable stores a view of it.
    auto attach(std::span<u8 const> bytes [[clang::lifetime_capture_by_this]]) -> void {
        m_bytes = bytes;
    }

    // Returned view cannot outlive this SymbolTable.
    [[nodiscard]]
    auto slice(usize const offset, usize const len) const [[clang::lifetimebound]]
        -> std::span<u8 const> {
        return m_bytes.subspan(offset, len);
    }

    // Visitor is synchronous and does not escape for_each().
    using ByteVisitor = auto (*)(u8, void *) -> void;
    auto for_each(ByteVisitor cb [[clang::noescape]], void *ctx [[clang::noescape]]) const -> void;

  private:
    std::span<u8 const> m_bytes;
};
```

### Limits of `[[clang::lifetimebound]]`

Without `-Wlifetime-safety`, `[[clang::lifetimebound]]` primarily analyzes
single expressions and direct returns. Two gaps to keep in mind:

1. **Multi-statement escape:** `auto *p = find(local_guard); return p;` is
   missed by `-Wreturn-stack-address` alone, whereas `-Wlifetime-safety`
   catches it via CFG loan tracking.
1. **Unwrapping through a value wrapper:** if `find()` returns
   `Result<Line *, Status>` with `guard [[clang::lifetimebound]]`, annotating
   `Result::unwrap()` with `[[clang::lifetimebound]]` ties the returned `Line *`
   to the temporary `Result` rather than to `guard`, producing false positives
   even when `guard` outlives the call. Use a
   [with-function](techniques.md#with-function) (`irq::with_line`) when you
   want the compiler to close that escape completely.
