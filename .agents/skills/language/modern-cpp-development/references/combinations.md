# Techniques together

Most mechanisms need two or three entries of [techniques.md](techniques.md),
[memory-abi-and-safety.md](memory-abi-and-safety.md), or
[concurrency-and-locking.md](concurrency-and-locking.md) at once. Each section
here is one situation: the parts, a whole example that compiles with the
kernel's flags, what each part refuses, and when less is enough.

| You are designing                                     | Start from                    |
|-------------------------------------------------------|-------------------------------|
| a call from user space that takes numbers and names an object | [the checked edge](#checked-edge) |
| a lookup under RCU or with interrupts off             | [the borrowed lookup](#borrowed-lookup) |
| something filled, then handed over, then drained      | [the one-way transfer](#one-way-transfer) |
| an initialisation of several steps that can fail      | [the transaction](#transaction) |
| a family of drivers behind one interface              | [the driver family](#driver-family) |
| a table with a row for every enumerator               | [the complete table](#complete-table) |
| one walk with different things to do at each step     | [the thin walk](#thin-walk)   |
| a block of device registers                           | [the register block](#register-block) |
| a raw DMA or firmware buffer mapped into typed records | [the implicit-lifetime boundary](#implicit-lifetime-boundary) |
| a small owning handle returned in registers           | [the register-returned handle](#register-returned-handle) |
| a zero-stack-growth opcode or state dispatcher        | [the tail-call dispatch machine](#tail-call-dispatch-machine) |

Do not copy a whole combination because one part fits. Each part must refuse a
mistake that somebody can make in the code you are writing.

## Checked edge

Checked value + strong type + `Result`. The numbers become types in the system
call, once. Behind it no function takes a bare `u32`, so none checks again, and
none forgets.

```cpp
enum class IoResource : u32 {};

class PortRange final {
  public:
    [[nodiscard]]
    static constexpr auto try_from(u32 const base, u32 const count) -> ktl::Result<PortRange> {
        if (count == 0 || base >= NUM_PORTS || count > NUM_PORTS - base) {
            return ustl::err(Status::InvArgs);
        }
        return ustl::ok(PortRange{base, count});
    }

    constexpr auto operator==(PortRange const &) const -> bool = default;

  private:
    static constexpr auto NUM_PORTS = u32{65'536};

    constexpr PortRange(u32 const base, u32 const count) : m_base(base), m_count(count) {}

    u32 m_base;
    u32 m_count;
};

auto open_ports(IoResource resource, PortRange range) -> Status;

auto sys_open_ports(u32 const resource, u32 const base, u32 const count) -> Status {
    auto const range = PortRange::try_from(base, count);
    if (range.is_err()) {
        return range.unwrap_err();
    }
    return open_ports(IoResource{resource}, *range);
}
```

- The private constructor refuses a range that was never checked.
- `IoResource` refuses the base in the place of the resource.
- Less is enough when one function takes the numbers and uses them itself.

## Borrowed lookup

Proof token + refused temporary + lifetime bound + with-function. The caller who
needs one operation uses the function; the one who needs more holds the guard.

```cpp
class ReadGuard final {
  public:
    [[nodiscard("the read section lasts as long as the named guard")]]
    ReadGuard();
    ~ReadGuard();
    ReadGuard(ReadGuard const &) = delete ("one guard, one section");
    auto operator=(ReadGuard const &) -> ReadGuard & = delete ("one guard, one section");
};

class Line {
  public:
    auto mask() -> Status;
};

class LineTable {
  public:
    [[nodiscard]]
    auto find(VIrqNum id, ReadGuard const &guard [[clang::lifetimebound]]) -> Line *;
    auto find(VIrqNum id, ReadGuard const &&guard) -> Line * = delete ("name the guard");
};

template <std::invocable<Line &> Operation>
    requires std::same_as<std::invoke_result_t<Operation, Line &>, Status>
auto with_line(LineTable &table, VIrqNum const id, Operation &&operation) -> Status {
    ReadGuard const guard;
    auto *const line = table.find(id, guard);
    if (line == nullptr) {
        return Status::NotFound;
    }
    return std::invoke(std::forward<Operation>(operation), *line);
}

auto mask_line(LineTable &table, VIrqNum const id) -> Status {
    return with_line(table, id, [](Line &line) -> Status { return line.mask(); });
}
```

- The token refuses a lookup outside a read section. The deleted overload
  refuses a section that ends with the expression. `requires` refuses an
  operation that drops its status.
- In the tree: `irq::Domain::find_line()` and `irq/line_access.hpp`, which have
  neither the deleted overload nor the lifetime bound.
- Less is enough, `TA_REQUIRES`, when the protection is a lock.

## One-way transfer

Typestate + passkey + `[[nodiscard]]` + scope. Each state is a type that owns
the contents, and destroying either one releases what is left in it.

```cpp
template <typename... Owners>
class Key final {
  private:
    friend Owners...;
    constexpr Key() {}
};

using PageBuffer = ustl::collections::StaticVec<PhysAddr, 64>;

class FullTransfer;

class [[nodiscard("a transfer that is dropped gives its pages back")]] OpenTransfer final {
  public:
    OpenTransfer() = default;

    [[nodiscard]]
    auto append(PhysAddr page) -> Status;

    [[nodiscard]]
    auto seal() && -> FullTransfer;

  private:
    PageBuffer m_pages;
};

class [[nodiscard]] FullTransfer final {
  public:
    FullTransfer(Key<OpenTransfer>, PageBuffer pages) : m_pages(std::move(pages)) {}

    [[nodiscard]]
    auto pages() const [[clang::lifetimebound]] -> std::span<PhysAddr const> {
        return {m_pages.data(), m_pages.size()};
    }

  private:
    PageBuffer m_pages;
};

auto OpenTransfer::seal() && -> FullTransfer {
    return FullTransfer{{}, std::move(m_pages)};
}

auto supply(FullTransfer transfer) -> Status;
```

- `append()` after `seal()` and `supply()` of an open transfer do not compile.
  The key keeps anybody else from making a full one.
- `clang-tidy` reports a second `std::move(open).seal()`.
- Less is enough, an enum and `ASSERT`, when the object is shared or may not
  move.

## Transaction

Scope with cancel + `Result`. Each step that succeeds registers its undo at
once, beside it. Success cancels them all, and no error path names a step.

```cpp
struct Ring {
    u64 frame;
    u32 vector;
};

auto allocate_frame() -> ktl::Result<u64>;
auto free_frame(u64 frame) -> void;
auto claim_vector() -> ktl::Result<u32>;
auto release_vector(u32 vector) -> void;
auto start_device(u64 frame, u32 vector) -> Status;

[[nodiscard]]
auto create_ring() -> ktl::Result<Ring> {
    auto const frame = allocate_frame();
    if (frame.is_err()) {
        return ustl::err(frame.unwrap_err());
    }
    auto undo_frame = gktl::defer([&frame] -> void { free_frame(*frame); });

    auto const vector = claim_vector();
    if (vector.is_err()) {
        return ustl::err(vector.unwrap_err());
    }
    auto undo_vector = gktl::defer([&vector] -> void { release_vector(*vector); });

    if (auto const status = start_device(*frame, *vector); status != Status::Ok) {
        return ustl::err(status);
    }

    undo_vector.cancel();
    undo_frame.cancel();
    return ustl::ok(Ring{*frame, *vector});
}
```

- The undo runs in reverse order, since locals are destroyed last-first.
- A step added in the middle needs one `defer` and one `cancel`, and touches no
  error path.
- Better still when each resource already has an owning type: then there is
  nothing to cancel, only to move into the result.

## Driver family

Concept + optional capability + constant argument + ops table. The driver is an
ordinary class. A `consteval` function makes its table, so a slot cannot hold a
function of the wrong shape, and a missing one is a decision.

```cpp
struct Device {
    struct Ops {
        auto (*arm)(Device &, u64) -> Status;
        // Null when the device keeps time through a suspend.
        auto (*suspend)(Device &) -> Status;
    };

    Ops const *ops;
};

template <typename T>
concept TimerDriver = std::derived_from<T, Device> && requires(T &driver, u64 const deadline) {
    { driver.arm(deadline) } -> std::same_as<Status>;
};

template <TimerDriver Driver>
consteval auto make_ops() -> Device::Ops {
    Device::Ops ops{};
    ops.arm = [](Device &device, u64 const deadline) -> Status {
        return static_cast<Driver &>(device).arm(deadline);
    };
    if constexpr (requires { &Driver::suspend; }) {
        static_assert(
            requires(Driver &driver) {
                { driver.suspend() } -> std::same_as<Status>;
            }, "suspend must be `auto suspend() -> Status`");
        ops.suspend = [](Device &device) -> Status {
            return static_cast<Driver &>(device).suspend();
        };
    }
    return ops;
}

template <TimerDriver Driver>
inline constexpr Device::Ops OPS_OF = make_ops<Driver>();

class Hpet final: public Device {
  public:
    Hpet() : Device{&OPS_OF<Hpet>} {}

    auto arm(u64 deadline) -> Status;
};

static_assert(OPS_OF<Hpet>.suspend == nullptr);
```

- The concept refuses a driver without `arm`. The `static_assert` refuses a
  `suspend` whose signature drifted, which would otherwise look absent.
- In the tree the device is a member and not a base, found with a member
  pointer: `ClockEventDevice` and `gktl::VtablePacker`. Use that form there.
- Less is enough, a hand-written table, with two drivers and no optional slot.

## Complete table

`enum class` + checked table + `views::enumerate`. One row for each enumerator,
in order, so lookup is an index. Forgetting a row stops the build.

```cpp
enum class FaultKind : u8 {
    Read,
    Write,
    Execute,
    COUNT,
};

struct FaultRow {
    FaultKind kind;
    std::string_view name;
    bool needs_write;
};

inline constexpr auto FAULT_ROWS = std::to_array<FaultRow>({
    {.kind = FaultKind::Read, .name = "read", .needs_write = false},
    {.kind = FaultKind::Write, .name = "write", .needs_write = true},
    {.kind = FaultKind::Execute, .name = "execute", .needs_write = false},
});

consteval auto rows_match_enum() -> bool {
    return std::ranges::all_of(std::views::enumerate(FAULT_ROWS), [](auto const &entry) -> bool {
        auto const &[index, row] = entry;
        return std::to_underlying(row.kind) == index && !row.name.empty();
    });
}

static_assert(FAULT_ROWS.size() == std::to_underlying(FaultKind::COUNT),
              "add a row to FAULT_ROWS for each FaultKind");
static_assert(rows_match_enum(), "FAULT_ROWS must be in the order of FaultKind");

[[nodiscard]]
constexpr auto row_of(FaultKind const kind) -> FaultRow const & {
    return FAULT_ROWS[std::to_underlying(kind)];
}
```

- Two assertions, because each has its own fix, and the message says it.
- When the rows are types, the table is a type list, and `template for` over
  `std::type_identity<Rows>{}...` does the same check.
- Less is enough, a `switch` without `default`, for one answer per enumerator:
  `-Wswitch` already refuses a missing case.

## Thin walk

Concept at the edge + erased core + non-owning `FunctionRef`. The walk is long
and compiled once in a `.cpp` file. The caller passes any lambda of any capture
size with zero allocation and zero wrapper lambda.

```cpp
struct Leaf {
    PhysAddr frame;
    usize size;
};

enum class Walk : u8 { Continue, Stop };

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

class PageTree {
  public:
    // Out-of-line in .cpp: compiled once, passes visitor in two registers.
    auto for_each_leaf(FunctionRef<Walk(Leaf const &)> visit [[clang::noescape]]) const -> void;
};

auto resident_bytes(PageTree const &tree) -> usize {
    usize bytes = 0;
    tree.for_each_leaf([&bytes](Leaf const &leaf) -> Walk {
        bytes += leaf.size;
        return Walk::Continue;
    });
    return bytes;
}
```

- `Walk` refuses the question of what `true` means. `FunctionRef` fits in two
  registers and accepts captures of any size without a 24-byte SBO ceiling.
- `[[clang::noescape]]` tells the compiler the visitor cannot outlive the call.
- Use `ustl::function::Function` instead only if the callee stores the callback
  after returning.
- Less is enough, a plain header template, when the walk is short or has one
  caller.

## Register block

Constant argument + strong type + `requires`. The offset, the type of the value
and the allowed direction are part of the register's type.

```cpp
enum class Access : u8 { ReadOnly, WriteOnly, ReadWrite };

template <usize Offset, typename Value, Access Direction>
    requires(sizeof(Value) == sizeof(u32) && std::is_trivially_copyable_v<Value>)
struct Register {
    static auto read(std::uintptr_t const base) -> Value
        requires(Direction != Access::WriteOnly)
    {
        return std::bit_cast<Value>(*reinterpret_cast<u32 volatile const *>(base + Offset));
    }

    static auto write(std::uintptr_t const base, Value const value) -> void
        requires(Direction != Access::ReadOnly)
    {
        *reinterpret_cast<u32 volatile *>(base + Offset) = std::bit_cast<u32>(value);
    }
};

enum class TimerCount : u32 {};
enum class TimerDivide : u32 { By1 = 0b1011, By16 = 0b0011 };

using InitialCount = Register<0x380, TimerCount, Access::ReadWrite>;
using CurrentCount = Register<0x390, TimerCount, Access::ReadOnly>;
using DivideConfig = Register<0x3E0, TimerDivide, Access::ReadWrite>;

auto restart_timer(std::uintptr_t const apic, TimerCount const count) -> void {
    DivideConfig::write(apic, TimerDivide::By16);
    InitialCount::write(apic, count);
}
```

- `CurrentCount::write()` does not compile, and neither does a count written to
  the divider.
- New device code starts from what the tree has, `arch/io/register_base.hpp` and
  `ustl::BitFields` for fields inside the word. This shows what the parts are
  for; it is not a second register library.

## Implicit-lifetime boundary

Layout proof + alignment check + `ustl::mem::start_lifetime_as_array` +
`std::span`. Turns raw physical/DMA memory into a typed view without strict
aliasing UB.

```cpp
struct RxDesc {
    u64 phys_addr;
    u32 length;
    u32 status;
};

static_assert(std::is_implicit_lifetime_v<RxDesc>);
static_assert(std::has_unique_object_representations_v<RxDesc>);
static_assert(sizeof(RxDesc) == 16 && offsetof(RxDesc, status) == 12);

[[nodiscard]]
auto map_rx_ring(void *const raw_ring, usize const byte_len) -> ktl::Result<std::span<RxDesc>> {
    if (raw_ring == nullptr || !std::is_sufficiently_aligned<alignof(RxDesc)>(raw_ring) ||
        (byte_len % sizeof(RxDesc)) != 0) {
        return ustl::err(Status::InvArgs);
    }
    auto const count = byte_len / sizeof(RxDesc);
    auto *const first = ustl::mem::start_lifetime_as_array<RxDesc>(
        std::assume_aligned<alignof(RxDesc)>(raw_ring), count);
    return ustl::ok(std::span<RxDesc>{first, count});
}
```

- `is_implicit_lifetime_v` refuses types that need a constructor to run.
- `has_unique_object_representations_v` refuses structs with padding holes.
- `start_lifetime_as_array` begins object lifetimes in place with zero copies
  and zero emitted instructions, unlike bare `reinterpret_cast`.

## Register-returned handle

`[[clang::trivial_abi]]` + move-only RAII + `= delete("reason")` +
`[[clang::reinitializes]]`. Returns an owning handle in a single register while
preserving unique ownership and static use-after-move checks.

```cpp
auto release_port(u32 id) noexcept -> void;

class [[nodiscard]] [[clang::trivial_abi]] PortHandle final {
  public:
    static constexpr u32 INVALID = ~u32{0};

    constexpr PortHandle() noexcept = default;
    explicit constexpr PortHandle(u32 const id) noexcept : m_id(id) {}

    PortHandle(PortHandle &&other) noexcept : m_id(std::exchange(other.m_id, INVALID)) {}

    auto operator=(PortHandle &&other) noexcept -> PortHandle & {
        if (this != &other) {
            reset();
            m_id = std::exchange(other.m_id, INVALID);
        }
        return *this;
    }

    ~PortHandle() {
        reset();
    }

    PortHandle(PortHandle const &) = delete ("port handle has a single owner");
    auto operator=(PortHandle const &) -> PortHandle & = delete ("port handle has a single owner");

    [[clang::reinitializes]]
    auto reset(u32 const next = INVALID) noexcept -> void {
        if (m_id != INVALID) {
            release_port(m_id);
        }
        m_id = next;
    }

    [[nodiscard]]
    constexpr auto id() const noexcept -> u32 {
        return m_id;
    }

  private:
    u32 m_id = INVALID;
};
```

- `[[clang::trivial_abi]]` lets x86-64 return `PortHandle` directly in `%eax`
  with no hidden stack slot.
- `[[clang::reinitializes]]` tells `bugprone-use-after-move` that calling
  `reset()` restores a moved-from handle to a valid state.
- Never apply `[[clang::trivial_abi]]` to a type whose address is observed
  across calls (intrusive nodes, locks, guards).

## Tail-call dispatch machine

Dense `enum class` + checked function-pointer table + `[[clang::musttail]]`.
Executes an arbitrarily long opcode stream in O(1) kernel stack space.

```cpp
enum class Op : u8 {
    Nop,
    Add,
    Halt,
    COUNT,
};

struct VmState;
using Handler = auto (*)(VmState &, u8 const *ip) -> Status;

struct VmState {
    Handler const *handlers;
    u64 acc;
};

auto handle_nop(VmState &vm, u8 const *const ip) -> Status {
    auto const next = ip[0];
    [[clang::musttail]] return vm.handlers[next](vm, ip + 1);
}

auto handle_add(VmState &vm, u8 const *const ip) -> Status {
    vm.acc += ip[0];
    auto const next = ip[1];
    [[clang::musttail]] return vm.handlers[next](vm, ip + 2);
}

auto handle_halt(VmState &, u8 const *) -> Status {
    return Status::Ok;
}

inline constexpr auto HANDLERS = std::to_array<Handler>({
    &handle_nop,
    &handle_add,
    &handle_halt,
});

static_assert(HANDLERS.size() == std::to_underlying(Op::COUNT),
              "add a handler for each Op");
```

- `[[clang::musttail]]` guarantees every transition compiles to a direct jump
  instead of growing the kernel stack.
- Every handler stays free of non-trivial locals so the tail-call contract is
  never silently broken by a destructor.
- Less is enough, a plain `while` + `switch`, when branch-predictor pressure or
  per-opcode code separation is not measured to matter.
