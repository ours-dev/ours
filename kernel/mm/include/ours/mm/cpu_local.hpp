/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_CPU_LOCAL_HPP
#define OURS_MM_CPU_LOCAL_HPP 1

#include <ours/arch/cpu_local.hpp>
#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/init.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/types.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <type_traits>

#include <cstddef>

#include <arch/auto_interrupt_disabler.hpp>
#include <ustl/function/invoke.hpp>
#include <ustl/util/nonconstructible.hpp>

#define CPU_LOCAL LINK_SECTION(".init.data.cpu_local") USED
#define CPU_LOCAL_SPECIAL(GROUP) LINK_SECTION(".init.data.cpu_local" GROUP) USED

/// Defines NAME, a CpuLocal::Object<T>, and has CpuLocal::init() construct one T for every possible
/// CPU. What follows NAME are the constructor's arguments, in which `cpu` is the CPU the object is
/// for. At namespace scope only; NAME may be a static member declared in its class. The order in
/// which two such objects are made is not defined, so no constructor may reach another one's, and
/// none may allocate: CpuLocal::init() runs before the slab.
#define CPU_LOCAL_OBJECT(T, NAME, ...)                                                             \
    CPU_LOCAL_OBJECT_NUMBERED(__COUNTER__, T, NAME __VA_OPT__(, ) __VA_ARGS__)
#define CPU_LOCAL_OBJECT_NUMBERED(NUMBER, T, NAME, ...)                                            \
    CPU_LOCAL_OBJECT_DEFINE(NUMBER, T, NAME __VA_OPT__(, ) __VA_ARGS__)
#define CPU_LOCAL_OBJECT_DEFINE(NUMBER, T, NAME, ...)                                              \
    CPU_LOCAL constinit ::ours::mm::CpuLocal::Object<T> NAME{};                                    \
    INIT_CODE static auto construct_cpu_local_object_##NUMBER(                                     \
        [[maybe_unused]] ::ours::CpuNum const cpu) -> void {                                       \
        NAME.construct(cpu __VA_OPT__(, ) __VA_ARGS__);                                            \
    }                                                                                              \
    LINK_SECTION(".init.percpu_ctors")                                                             \
    USED static constexpr ::ours::mm::CpuLocal::Constructor CPU_LOCAL_CTOR_##NUMBER =              \
        &construct_cpu_local_object_##NUMBER

namespace ours::mm {
/// What a `CPU_LOCAL` variable may be: a type whose every CPU's copy can be made by copying bytes,
/// since that is how CpuLocal::init() makes them, an atomic included. Any other type, such as one
/// that links to itself, is a CPU_LOCAL_OBJECT, which is constructed where it stays.
template <typename T>
concept CpuLocalValue = std::is_trivially_copyable_v<T>;

/// Per-CPU storage. The whole interface is one equation:
///
///     address = handle + offset(cpu)
///
/// A handle names an object: the same number on every CPU, what callers hold, and deliberately not
/// a usable pointer, since it points into the linker template, which must never be read or written.
/// `offset(cpu)`, `CPU_OFFSETS[cpu]`, is how far that CPU's storage sits from the template. The sum
/// always lands inside live storage, the static block or one of the dynamic chunks (`holds()`
/// states that, and debug builds check it on every resolve).
///
/// A `CPU_LOCAL` variable is emitted once, by the linker, and its address is its handle; the
/// dynamic allocator hands out handles in the same range, so static and dynamic objects are
/// addressed by the same single addition.
///
/// Each CPU owns a unit: its own copy of the template block, followed by room the dynamic allocator
/// hands out. Units are grouped by NUMA node, so their addresses are unrelated and `offset()` is a
/// lookup, not arithmetic on a stride. Dynamic chunks are separate allocations that reproduce the
/// same unit layout, which is what lets one handle name an object in any of them:
///
///     base(cpu) ---> +-----------------+-------------------+
///                    | copy of the     | dynamic area      |
///                    | linker template |                   |
///                    +-----------------+-------------------+
///                     \__ origin() .. origin() + static_span __/
///
/// On architectures with a base register (%gs on x86) the register holds `offset(cpu)`, so a static
/// object resolves in a single instruction: the handle is the variable's own address, which the
/// linker already baked into the instruction stream.
class CpuLocal {
    using Self = CpuLocal;

  public:
    template <typename T>
    class PerCpu;

    template <CpuLocalValue T, typename... Options>
    class Current;

    template <typename T>
    class Object;

    /// Constructs one CPU_LOCAL_OBJECT's instance for the CPU it is given.
    using Constructor = auto (*)(CpuNum) -> void;

    /// Handle value that names nothing. Handles live in the template's address
    /// range, which is never near zero, so null is free to mean empty.
    constexpr static auto NOWHERE = VirtAddr(0);

    /// Where CPU `cpu`'s storage begins.
    static auto base(CpuNum cpu) -> VirtAddr;

    /// Start of the address range handles live in -- the linker template.
    /// Nothing is read or written through it.
    static auto origin() -> VirtAddr;

    /// Whether `handle` names storage that exists: inside the static block, or
    /// inside a live dynamic chunk. The contract every resolve relies on.
    [[nodiscard]]
    static auto holds(VirtAddr handle) -> bool;

    /// `handle` on the calling CPU. Uses the base register rather than a lookup.
    FORCE_INLINE
    static auto resolve(VirtAddr handle) -> VirtAddr {
        DEBUG_ASSERT(Self::holds(handle), "Resolving a handle that names nothing");
        return handle + Self::read(CURRENT_CPU_OFFSET);
    }

    /// `handle` on `cpu`.
    FORCE_INLINE
    static auto resolve(VirtAddr handle, CpuNum cpu) -> VirtAddr {
        DEBUG_ASSERT(Self::holds(handle), "Resolving a handle that names nothing");
        return handle + usize(Self::offset_of(cpu));
    }

    /// Points the boot CPU at the linker-provided section so `CPU_LOCAL` variables are usable
    /// before the physical allocator exists: until `init()` runs the boot CPU is the canonical
    /// area, its offset zero.
    static auto init_early() -> void;

    /// Gives every possible CPU its own unit, copied from the canonical area, and constructs every
    /// CPU_LOCAL_OBJECT in it.
    ///
    /// Pre:
    ///   - The possible CPUs are known (InitLevel::CpuTopology), and the page allocator runs.
    static auto init() -> void;

    /// Installs `cpu`'s unit on the CPU that calls it. Each secondary CPU runs
    /// this once, on itself, during bring-up.
    static auto init_percpu(CpuNum cpu) -> void;

    class ScopedInstall;

    template <typename T, auto Option>
    class Pinned;

    /// Lets `CpuLocal::Pinned pinned{var, IrqSave}` name neither type.
    ///
    /// Behavior: a PerCpu matches both guides, and the second is the closer one. Marked unused
    /// because Clang reports them in every file that pins nothing.
    template <typename T, lockdep::OptionTagType Tag>
    [[maybe_unused]]
    Pinned(T &, Tag) -> Pinned<T, Tag{}>;

    template <typename T, lockdep::OptionTagType Tag>
    [[maybe_unused]]
    Pinned(PerCpu<T> &, Tag) -> Pinned<T, Tag{}>;

    /// The two below take a CPU_LOCAL variable and reach this CPU's copy. %gs holds `offset(cpu)`,
    /// so the displacement is the variable's own address, its handle, and nothing has to be
    /// subtracted first.
    template <CpuLocalValue T>
    FORCE_INLINE
    static auto read(T &t) -> T {
        static_assert(sizeof(t) <= sizeof(usize));
        return ArchCpuLocal::read<T>(VirtAddr{reinterpret_cast<usize>(&t)});
    }

    template <CpuLocalValue T>
    FORCE_INLINE
    static auto write(T &t, T value) -> void {
        static_assert(sizeof(t) <= sizeof(usize));
        return ArchCpuLocal::write<T>(VirtAddr{reinterpret_cast<usize>(&t)}, value);
    }

    /// Takes the address of a CPU_LOCAL variable's template copy and returns the address of a
    /// unit's copy, with the compiler unable to tell they are related: the addition is done in
    /// integer space, so the offset never forms an out-of-bounds pointer derived from `&t`, and an
    /// empty asm barrier launders the address before converting back so the optimizer cannot fold
    /// the load back to the template object.
    [[nodiscard]]
    FORCE_INLINE
    static auto relocate(void *base, isize offset) -> void * {
        auto address = reinterpret_cast<usize>(base) + usize(offset);
        asm("" : "+r"(address));
        return reinterpret_cast<void *>(address);
    }

    template <CpuLocalValue T>
    FORCE_INLINE
    static auto access(T &t) -> T & {
        return *static_cast<T *>(Self::relocate(&t, Self::read(CURRENT_CPU_OFFSET)));
    }

    template <CpuLocalValue T>
    FORCE_INLINE
    static auto access(T &t, CpuNum cpunum) -> T & {
        return *static_cast<T *>(Self::relocate(&t, Self::offset_of(cpunum)));
    }

    /// The CPU number the caller is running on, read out of its own unit.
    FORCE_INLINE
    static auto current_cpu() -> CpuNum {
        return Self::read(CURRENT_CPUNUM);
    }

    /// Whether `cpu` has a per-CPU unit installed, that is, whether `CPU_OFFSETS[cpu]` means
    /// anything yet. CpuLocal's own bookkeeping, set for the boot CPU by init_early() and for each
    /// secondary as it comes up; not ours::Cpu's online mask, which says the CPU has finished its
    /// architectural bring-up.
    [[nodiscard]]
    FORCE_INLINE
    static auto has_unit(CpuNum cpu) -> bool {
        return ONLINE_UNITS.load(std::memory_order_acquire).test(cpu);
    }

    template <CpuLocalValue T, typename F>
    FORCE_INLINE
    static auto with_current(T &t, F &&f) -> std::invoke_result_t<F, CpuNum, T &> {
        // current_cpu() rather than Cpu::id(), a forwarder to it: this is the hot path.
        auto const cpu = Self::current_cpu();
        // has_unit(), not Cpu::online_mask(): what this needs is a valid offset for the calling
        // CPU, which CpuLocal tracks. The online mask answers a later question (the boot CPU is not
        // in it until the end of init_arch_early()) and would fire on every per-CPU access before
        // then, including the first spin lock task::init_early() takes.
        DEBUG_ASSERT(Self::has_unit(cpu), "The calling CPU has no per-CPU unit");
        return ustl::function::invoke(f, cpu, Self::access(t, cpu));
    }

    /// Every CPU slot that has storage, in order. Not Cpu::online_mask(): a CPU can have storage
    /// and not be in it (init() gives the boot CPU its unit, but Cpu::set_state(Online) does not
    /// run until the end of init_arch_early(), and MemCache::init() runs inside that window, where
    /// a walk of the online mask would visit nothing), and these walks exist to reach every copy of
    /// an object, summing a counter or draining a cache, so a CPU that went offline still has its
    /// copy and skipping it loses data. Not possible_mask() either: before init() the boot CPU alone
    /// has storage, whatever the mask says.
    template <typename F>
    FORCE_INLINE
    static auto for_each_unit(F &&f) -> void {
        for (auto cpunum = CpuNum(0); cpunum < MAX_CPU; ++cpunum) {
            if (Self::CPU_OFFSETS[cpunum] == 0) {
                continue;
            }
            ustl::function::invoke(f, cpunum);
        }
    }

    /// For each instance on different CPU.
    template <CpuLocalValue T, typename F>
    FORCE_INLINE
    static auto for_each(T &t, F &&f) -> void {
        return Self::for_each_unit([&t, &f](CpuNum cpunum) {
            auto &current = Self::access(t, cpunum);
            ustl::function::invoke(f, cpunum, current);
        });
    }

    template <typename U, CpuLocalValue T, typename F>
    FORCE_INLINE
    static auto fold(T &t, U acc, F &&f) -> U {
        Self::for_each_unit([&acc, &t, &f](CpuNum cpunum) {
            auto &current = Self::access(t, cpunum);
            acc = ustl::function::invoke(f, cpunum, current, acc);
        });
        return acc;
    }

    /// Reserves `n` objects of `T` on every CPU slot and value-initializes each copy. The result is
    /// empty if `n == 0`, the size overflows, the alignment is invalid, or the dynamic area is
    /// exhausted. Only once init() has run: every possible CPU's copy is constructed here, since a
    /// CPU that comes online later must not find raw storage.
    template <typename T>
    static auto allocate(usize n = 1, usize align = alignof(T)) -> PerCpu<T>;

    /// Opaque on purpose: both are defined in cpu_local.cpp, so no other translation unit can do
    /// anything with the names. They are public only because that file instantiates their storage
    /// at namespace scope, which is not a member context and cannot reach a private nested type.
    class Dyn;
    class Mapper;

  private:
    /// Marks `cpu` as carrying a live unit (lock-free, safe under concurrent
    /// secondary CPU bring-up).
    static auto mark_unit_online(CpuNum cpu) -> void;

    /// `cpunum`'s offset, checked. A CPU with no unit has offset zero (init_early() clears the
    /// table and fills in only the boot CPU), and zero does not fail loudly: it resolves to the
    /// linker template itself, which nothing may write and which, in `.init.data.cpu_local`, is
    /// memory somebody else owns after reclaim_init_area(). Both the handle and the address are
    /// legal, so holds() cannot see it and nothing faults. Checked against the offset rather than
    /// has_unit(), which says a CPU has attached to its unit, a later event than the unit existing:
    /// init() fills every offset in one pass and writes each unit's own bookkeeping through
    /// access() in the next, long before those CPUs attach.
    FORCE_INLINE
    static auto offset_of(CpuNum cpunum) -> isize {
        DEBUG_ASSERT(cpunum < MAX_CPU, "Invalid CPU Number");
        DEBUG_ASSERT(Self::CPU_OFFSETS[cpunum] != 0,
                     "CPU[{}] has no per-CPU unit; resolving would land in the template", cpunum);
        return Self::CPU_OFFSETS[cpunum];
    }

    /// Binds the calling CPU to `cpunum`'s unit. `offset` is what the base
    /// register is loaded with.
    static auto attach_to_unit(CpuNum cpunum, isize offset) -> void;

    /// Reserves `size` bytes on every CPU. Returns the handle naming them, or
    /// `NOWHERE` when the dynamic area is exhausted.
    static auto allocate_raw(usize size, usize align) -> VirtAddr;

    static auto free_raw(VirtAddr handle, usize size) -> void;

    /// What a Pinned holds for the option |Option|, as `Type`. Specialised
    /// after Pinned, once per option; left undefined otherwise, so an option
    /// with no saver fails to compile instead of saving nothing.
    template <auto Option>
    struct PinnedSaver;

    static Mapper *MAPPER;
    static Dyn *DYN;

    static std::array<isize, MAX_CPU> CPU_OFFSETS;
    static std::atomic<CpuMask> ONLINE_UNITS;
    static isize CURRENT_CPU_OFFSET;
    static CpuNum CURRENT_CPUNUM;

    /// Every CPU_LOCAL_OBJECT is constructed. Set once by init(), on the boot CPU alone.
    static bool OBJECTS_BUILT;
};

/// One T for every possible CPU, constructed in that CPU's own unit and never moved.
///
/// The linker's template holds only room for it, so nothing ever copies a T: one that links to
/// itself, registers its address or knows its CPU is as good here as anywhere. Made with
/// CPU_LOCAL_OBJECT. The T's live as long as the kernel, and none is destroyed.
template <typename T>
class CpuLocal::Object final {
    static_assert(alignof(T) <= ArchCpuLocal::UNIT_ALIGN, "a unit is not aligned enough for T");

  public:
    constexpr Object() = default;

    /// The calling CPU's T.
    ///
    /// Pre:
    ///   - The caller stays on this CPU while it uses the T (CpuLocal::Pinned says why).
    FORCE_INLINE
    auto get() -> T & {
        DEBUG_ASSERT(OBJECTS_BUILT, "a per-CPU object is used before CpuLocal::init() made it");
        return *std::launder(reinterpret_cast<T *>(&CpuLocal::access(m_storage)));
    }

    /// |cpu|'s T.
    FORCE_INLINE
    auto get(CpuNum const cpu) -> T & {
        DEBUG_ASSERT(OBJECTS_BUILT, "a per-CPU object is used before CpuLocal::init() made it");
        return *std::launder(reinterpret_cast<T *>(&CpuLocal::access(m_storage, cpu)));
    }

    /// The value of |Field| in the calling CPU's T, read in one instruction.
    ///
    /// Behavior: the value is that of the CPU the caller is on at that instant, with nothing held
    /// off. Through get() it would be two reads, and the caller could change CPU between them.
    template <auto Field>
    FORCE_INLINE
    auto read() {
        DEBUG_ASSERT(OBJECTS_BUILT, "a per-CPU object is used before CpuLocal::init() made it");
        // Compute the field byte offset from CPU 0's live constructed T rather than forming a T &
        // over the unconstructed linker template bytes in m_storage ([basic.life]/7). The address
        // difference cancels the base pointer and folds to a constant offset.
        auto const &live = get(CpuNum{0});
        auto const &member = live.*Field;
        using FieldType = std::remove_cvref_t<decltype(member)>;
        static_assert(CpuLocalValue<FieldType> && sizeof(FieldType) <= sizeof(usize),
                      "CpuLocal::Object::read requires a register-sized CpuLocalValue field");
        auto const offset = reinterpret_cast<usize>(std::addressof(member)) -
                            reinterpret_cast<usize>(std::addressof(live));
        return ArchCpuLocal::read<FieldType>(
            VirtAddr{reinterpret_cast<usize>(m_storage.data()) + offset});
    }

    /// Makes |cpu|'s T, for the function CPU_LOCAL_OBJECT defines, which CpuLocal::init() calls.
    template <typename... Args>
    auto construct(CpuNum const cpu, Args &&...args) -> void {
        std::construct_at(reinterpret_cast<T *>(&CpuLocal::access(m_storage, cpu)),
                          static_cast<Args &&>(args)...);
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(Object);

    alignas(T) std::array<std::byte, sizeof(T)> m_storage{};
};

/// Points the calling CPU's base register at `cpu`'s unit for the lifetime of the object, and puts
/// back whatever it held before. For entry paths that cannot trust the base register: on x86 an NMI
/// or #MC can land between SYSCALL and its swapgs, or between the exit swapgs and SYSRET (and in
/// the same spots around every interrupt from ring 3), where the saved CS says ring 0 while
/// %gs.base is still the user's, which with FSGSBASE ring 3 can set to anything. Those paths do not
/// ask what %gs holds: the caller works out which CPU it is on without it (on x86 from TR, which
/// user mode cannot load) and hands the number in. Putting back the old value, rather than deciding
/// what ought to be there, lets one path serve every window, and the swapped-out value in
/// KERNEL_GS_BASE is never touched.
///
/// Neither end touches per-CPU storage: the constructor reads CPU_OFFSETS by its ordinary address
/// and the rest is the register itself, so the object is usable while %gs is still wrong. It reads
/// the table directly rather than through offset_of(), whose "this CPU has a unit" assertion is
/// false before CpuLocal::init_early(), when the boot CPU runs on the template with offset 0 and an
/// NMI is no less possible.
class [[nodiscard(
    "name the guard so the CPU base is restored at scope exit")]] CpuLocal::ScopedInstall final {
  public:
    FORCE_INLINE
    explicit ScopedInstall(CpuNum cpu)
        : m_saved(ArchCpuLocal::installed()) {
        DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU number: {}", cpu);
        ArchCpuLocal::install(CpuLocal::CPU_OFFSETS[cpu]);
    }

    FORCE_INLINE
    ~ScopedInstall() {
        ArchCpuLocal::install(m_saved);
    }

  private:
    ScopedInstall(ScopedInstall const &) = delete ("the old base is put back once");
    auto operator=(ScopedInstall const &)
        -> ScopedInstall & = delete ("the old base is put back once");

    /// What the base register held when the object was made.
    isize m_saved;
};

/// Owning handle to a per-CPU allocation. Holds a handle, never a usable pointer: the same handle
/// names the objects on every CPU, and no single address would be right for more than one of them,
/// so the type offers no way to dereference it.
template <typename T>
class CpuLocal::PerCpu final {
    using Self = PerCpu;
    friend class CpuLocal;

  public:
    PerCpu() : m_handle(NOWHERE), m_count(0) {}

    PerCpu(Self &&other) : m_handle(other.m_handle), m_count(other.m_count) {
        other.m_handle = NOWHERE;
        other.m_count = 0;
    }

    ~PerCpu() {
        reset();
    }

    auto operator=(Self &&other) -> Self & {
        if (this != &other) {
            reset();
            m_handle = other.m_handle;
            m_count = other.m_count;
            other.m_handle = NOWHERE;
            other.m_count = 0;
        }
        return *this;
    }

    /// The calling CPU's copy.
    FORCE_INLINE
    auto ptr_mut() -> T * {
        if (m_handle == NOWHERE) {
            return nullptr;
        }
        return reinterpret_cast<T *>(CpuLocal::resolve(m_handle));
    }

    FORCE_INLINE
    auto ref_mut() -> T & {
        DEBUG_ASSERT(m_handle != NOWHERE, "Dereferencing an empty PerCpu");
        return *reinterpret_cast<T *>(CpuLocal::resolve(m_handle));
    }

    /// `cpunum`'s copy.
    FORCE_INLINE
    auto ref_mut(CpuNum cpunum) -> T & {
        DEBUG_ASSERT(m_handle != NOWHERE, "Dereferencing an empty PerCpu");
        return *reinterpret_cast<T *>(CpuLocal::resolve(m_handle, cpunum));
    }

    /// `cpunum`'s copy, to read.
    FORCE_INLINE
    auto ref(CpuNum cpunum) const -> T const & {
        DEBUG_ASSERT(m_handle != NOWHERE, "Dereferencing an empty PerCpu");
        return *reinterpret_cast<T const *>(CpuLocal::resolve(m_handle, cpunum));
    }

    /// Unlike the static `CpuLocal::with_current`, the callback takes only the
    /// object: a handle already names one thing, and the CPU number is a
    /// `current_cpu()` away.
    template <typename F>
    FORCE_INLINE
    auto with_current(F &&f) -> std::invoke_result_t<F, T &> {
        return ustl::function::invoke(f, ref_mut());
    }

    template <typename F>
    FORCE_INLINE
    auto for_each(F &&f) -> void {
        if (m_handle == NOWHERE) {
            return;
        }
        CpuLocal::for_each_unit(
            [this, &f](CpuNum cpunum) { ustl::function::invoke(f, cpunum, ref_mut(cpunum)); });
    }

    template <typename F>
    FORCE_INLINE
    auto for_each(F &&f) const -> void {
        if (m_handle == NOWHERE) {
            return;
        }
        CpuLocal::for_each_unit(
            [this, &f](CpuNum cpunum) { ustl::function::invoke(f, cpunum, ref(cpunum)); });
    }

    /// Destroys every CPU's copy and releases the reservation.
    auto reset() -> void {
        if (m_handle == NOWHERE) {
            return;
        }

        CpuLocal::for_each_unit([this](CpuNum const cpunum) {
            auto *const base = reinterpret_cast<T *>(CpuLocal::resolve(m_handle, cpunum));
            for (auto i = m_count; i-- > 0;) {
                std::destroy_at(base + i);
            }
        });

        CpuLocal::free_raw(m_handle, m_count * sizeof(T));
        m_handle = NOWHERE;
        m_count = 0;
    }

    [[nodiscard]]
    auto count() const -> usize {
        return m_count;
    }

    explicit operator bool() const {
        return m_handle != NOWHERE;
    }

  private:
    PerCpu(VirtAddr handle, usize count) : m_handle(handle), m_count(count) {}

    PerCpu(PerCpu const &) = delete ("one handle owns the allocation: move it");
    auto operator=(PerCpu const &) -> PerCpu & = delete ("one handle owns the allocation: move it");
    VirtAddr m_handle;
    usize m_count;
};

template <typename T>
auto CpuLocal::allocate(usize n, usize align) -> PerCpu<T> {
    if (n == 0 || n > ~usize{0} / sizeof(T)) {
        return PerCpu<T>();
    }
    if (align == 0 || (align & (align - 1)) != 0 || align > ArchCpuLocal::UNIT_ALIGN) {
        DEBUG_ASSERT(false, "Invalid alignment {} for CpuLocal::allocate", align);
        return PerCpu<T>();
    }
    auto effective_align = align;
    if (effective_align < alignof(T)) {
        effective_align = alignof(T);
    }
    if (effective_align > ArchCpuLocal::UNIT_ALIGN) {
        return PerCpu<T>();
    }

    auto const handle = Self::allocate_raw(n * sizeof(T), effective_align);
    if (Self::NOWHERE == handle) {
        return PerCpu<T>();
    }

    Self::for_each_unit([handle, n](CpuNum const cpunum) {
        auto *const base = reinterpret_cast<T *>(Self::resolve(handle, cpunum));
        for (auto i = usize(0); i < n; ++i) {
            std::construct_at(base + i);
        }
    });

    return PerCpu<T>(handle, n);
}

/// The calling CPU's copy of a per-CPU object, for a scope in which the caller cannot be moved off
/// this CPU or have that copy changed under it. access(), with_current(), current_cpu() and
/// PerCpu::ref_mut() work out which CPU is running once and hand the answer back; nothing keeps it
/// true afterwards, because the kernel preempts on interrupt exit (arch_handle_exception() calls
/// Thread::Current::preempt()), so a thread can resume on another CPU holding the first one's copy,
/// or find that the thread which ran in between changed the copy under it. The resolve itself is
/// the moment that has to be covered: this object protects first and resolves second, in the one
/// order that works. The savers are its first member, so interrupts are off or preemption is held,
/// whichever |Options| ask for, before the constructor resolves anything, and they are destroyed
/// last, once the reference is gone. There is no way to get the reference without the protection.
///
/// |Options| are the tags a lock's Guard takes (<ours/lockdep.hpp>), meaning what they mean on a
/// spin lock; at least one is required, as a Guard on a spin lock requires one:
///
///   - PreemptDisable: only threads touch the object. Other threads on this CPU are held off;
///     interrupts still arrive. It goes through the current thread's PreemptionState, so it
///     cannot be used before the first thread exists.
///   - IrqSave: an interrupt handler touches it too. Interrupts off also means no preemption,
///     and this is the one option usable before the first thread exists.
///   - IrqSaveAndPreemptDisable: as IrqSave, for a scope that may wake a thread, so the
///     reschedule the wake asks for waits for the scope to end (the rule spin_lock.hpp gives
///     for its Guard).
///
/// Outside what it covers: other CPUs (access(t, cpu), for_each() and fold() reach this copy from
/// elsewhere, so an object they write still needs a lock or atomics), and blocking (holding
/// preemption off does not stop a thread that sleeps from switching away, see AutoPreemptDisabler;
/// debug builds check on the way out that the thread is still on the CPU it was pinned to). Not
/// every per-CPU read needs it: a value that is the same for the calling thread whichever CPU it
/// reads it on, such as the current thread pointer, needs only one instruction, CpuLocal::read(),
/// which is what Current<T>::get() does for a T that fits in a register. Pinning is for a copy the
/// caller goes on using.
template <typename T, auto Option>
class [[nodiscard("name the guard so the CPU stays pinned for the scope")]]
CpuLocal::Pinned final {
  public:
    /// The calling CPU's copy of a CPU_LOCAL variable.
    FORCE_INLINE
    Pinned(T &var, lockdep::OptionTag<Option>)
        requires CpuLocalValue<T>
        : m_saver(), m_cpu(CpuLocal::current_cpu()), m_object(&CpuLocal::access(var, m_cpu)) {}

    /// The calling CPU's copy of a dynamic allocation.
    FORCE_INLINE
    Pinned(PerCpu<T> &percpu, lockdep::OptionTag<Option>)
        : m_saver(), m_cpu(CpuLocal::current_cpu()), m_object(&percpu.ref_mut(m_cpu)) {}

    /// The body runs before any member is destroyed, so the check is made
    /// while the saver is still holding: the CPU seen here is the one the
    /// whole scope ran on unless the scope itself gave the CPU away.
    FORCE_INLINE
    ~Pinned() {
        DEBUG_ASSERT(CpuLocal::current_cpu() == m_cpu,
                     "Pinned to CPU[{}] but leaving on CPU[{}]: the scope blocked", m_cpu,
                     CpuLocal::current_cpu());
    }

    FORCE_INLINE
    auto operator*() const -> T & {
        return *m_object;
    }

    FORCE_INLINE
    auto operator->() const -> T * {
        return m_object;
    }

    /// The CPU whose copy this is, which is also the CPU the caller is on for
    /// as long as the object lives.
    [[nodiscard]]
    FORCE_INLINE
    auto cpu() const -> CpuNum {
        return m_cpu;
    }

  private:
    Pinned(Pinned const &) = delete ("the pin ends with the scope that made it");
    auto operator=(Pinned const &)
        -> Pinned & = delete ("the pin ends with the scope that made it");

    /// Declared first because members are initialised in declaration order and destroyed in
    /// reverse: the saver is constructed before the resolve below and destroyed after everything
    /// else.
    [[no_unique_address]]
    typename CpuLocal::PinnedSaver<Option>::Type m_saver;

    CpuNum m_cpu;
    T *m_object;
};

/// The savers a CpuLocal::Pinned holds for each option: the same types a spin lock's Guard holds
/// for the same tag (see spin_lock.hpp), so an option means one thing whether it guards a lock or
/// pins a CPU. Spelled out here rather than taken from lockdep's own lookup, which is that
/// library's machinery for its Guard. task::AutoPreemptDisabler is incomplete here and cannot be
/// completed (its header includes thread.hpp, which includes this one): naming it in an alias needs
/// only the declaration in <ours/task/types.hpp>, and a Pinned<T, PreemptDisable> needs
/// <ours/task/auto_preempt_disabler.hpp> where it is used. IrqSaveAndPreemptDisable is an explicit
/// two-member struct rather than std::tuple, so member declaration order guarantees construction
/// and destruction order across standard libraries: interrupts disable first and restore last,
/// while preemption re-enables first with interrupts still off.
template <>
struct CpuLocal::PinnedSaver<IrqSave> {
    using Type = ::arch::AutoInterruptDisabler;
};

template <>
struct CpuLocal::PinnedSaver<PreemptDisable> {
    using Type = task::AutoPreemptDisabler;
};

template <>
struct CpuLocal::PinnedSaver<IrqSaveAndPreemptDisable> {
    template <typename First, typename Second>
    struct Pair final {
        First first;
        Second second;
    };
    using Type = Pair<::arch::AutoInterruptDisabler, task::AutoPreemptDisabler>;
};

/// A per-CPU variable of its own for T, a scalar read and written as a value: in every use a pointer
/// that names which object is current on this CPU (the running Thread, this CPU's PmNode). |Options|
/// tell apart two variables of one type.
///
/// Each access is one instruction. Through access() a read is two (load %gs:CURRENT_CPU_OFFSET, then
/// the slot at template + offset), and a thread preempted between them and resumed on another CPU
/// loads the first CPU's slot, which for Thread::Current names whichever thread that CPU switched
/// to. In one, a preemption lands before or after it, and the slot read is that of the CPU the
/// caller is on at that instant. An object per CPU is a CPU_LOCAL_OBJECT.
template <CpuLocalValue T, typename... Options>
class CpuLocal::Current {
    static_assert(std::is_scalar_v<T> && sizeof(T) <= sizeof(usize),
                  "an object per CPU is a CPU_LOCAL_OBJECT");

  public:
    FORCE_INLINE
    static auto get() -> T {
        return CpuLocal::read(CURRENT_INSTANCE);
    }

    FORCE_INLINE
    static auto get(CpuNum cpunum) -> T & {
        return CpuLocal::access(CURRENT_INSTANCE, cpunum);
    }

    FORCE_INLINE
    static auto set(T const &t) -> void {
        CpuLocal::write(CURRENT_INSTANCE, t);
    }

    FORCE_INLINE
    static auto set(T const &t, CpuNum cpunum) -> void {
        CpuLocal::access(CURRENT_INSTANCE, cpunum) = t;
    }

  protected:
    static T CURRENT_INSTANCE;
};

template <CpuLocalValue T, typename... Options>
CPU_LOCAL inline T CpuLocal::Current<T, Options...>::CURRENT_INSTANCE;

} // namespace ours::mm

#endif // #ifndef OURS_MM_CPU_LOCAL_HPP
