# Techniques together

Most mechanisms need two or three entries of [techniques.md](techniques.md) at
once. Each section here is one situation: the parts, a whole example that
compiles with the kernel's flags, what each part refuses, and when less is
enough.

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

- The undo runs in the reverse order, since the locals are destroyed that way.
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

`enum class` + checked table + `template for`. One row for each enumerator, in
order, so the lookup is an index. Forgetting the row stops the build.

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

Concept at the edge + erased core + callback. The walk is long and is compiled
once. The caller writes a lambda with its own types.

```cpp
struct Leaf {
    PhysAddr frame;
    usize size;
};

enum class Walk : u8 { Continue, Stop };

class PageTree {
  public:
    template <std::invocable<Leaf const &> Visit>
        requires std::same_as<std::invoke_result_t<Visit &, Leaf const &>, Walk>
    auto for_each_leaf(Visit &&visit) const -> void {
        walk([&visit](Leaf const &leaf) -> Walk { return std::invoke(visit, leaf); });
    }

  private:
    using Visitor = ustl::function::Function<auto(Leaf const &)->Walk>;

    // In the .cpp: one copy, one indirect call for each leaf.
    auto walk(Visitor const &visit) const -> void;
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

- `Walk` refuses the question of what `true` means. The inner lambda captures
  one reference, so the caller's may be of any size.
- In the tree: `mm::AccessedVisitor` and its `void *context` are passed through
  the address space, the mappings and the page table, and each layer could pass
  one `Visitor const &`.
- Less is enough, a plain template, when the walk is short or one caller uses
  it. Nothing erased is needed then.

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
