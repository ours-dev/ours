/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_HANDLE_HPP
#define OURS_OBJECT_HANDLE_HPP 1

#include <ours/handle.hpp>
#include <ours/object/badge.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/types.hpp>

#include <atomic>
#include <concepts>

#include <ustl/box.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
/// How a handle's base value is laid out (docs/architecture/object/handle-lookup.md).
///
///   [31..30]  reserved, always 0, so the value can be shifted left by two to make room
///             for the fixed low bits of a user value
///   [29..18]  generation, bumped every time the arena slot is reused
///   [17..0]   arena index
///
/// The index space is 2^18 slots; only the first HANDLE_ARENA_SLOTS of them are backed by memory.
constexpr u32 HANDLE_RESERVED_BITS = 2;
constexpr u32 HANDLE_INDEX_BITS = 18;
constexpr u32 HANDLE_MAX_COUNT = u32{1} << HANDLE_INDEX_BITS;
constexpr u32 HANDLE_INDEX_MASK = HANDLE_MAX_COUNT - 1;
constexpr u32 HANDLE_GENERATION_SHIFT = HANDLE_INDEX_BITS;
constexpr u32 HANDLE_GENERATION_MASK =
    ((u32{1} << (32 - HANDLE_RESERVED_BITS)) - 1) & ~HANDLE_INDEX_MASK;
static_assert((HANDLE_MAX_COUNT & (HANDLE_MAX_COUNT - 1)) == 0,
              "the index is taken with a mask, so the count must be a power of two");
static_assert((HANDLE_GENERATION_MASK >> HANDLE_GENERATION_SHIFT) >= 255,
              "a generation that wraps within a few reuses defends nothing");

/// How many arena slots exist. Fixed and backed up front: the kernel address space cannot fault
/// pages in on demand, so reserving all 2^18 slots and committing them as used needs an explicit
/// commit path (P1). Running out is an ordinary NoResource, not a panic.
constexpr u32 HANDLE_ARENA_SLOTS = u32{1} << 12;
static_assert(HANDLE_ARENA_SLOTS <= HANDLE_MAX_COUNT);

/// The live handles one process has created (HANDLE_MAX_PER_PROCESS), a bound per process besides
/// the arena's own size (design 4.8 of the userspace interface). Its own small object, shared by
/// the process and by every handle it created, because a handle can outlive its creator (sent to
/// another process, or queued in a message) and has to give its count back, to an account that is
/// still there.
class HandleAccount: public ustl::RefCounted<HandleAccount, ustl::sync::ThreadSafePolicy> {
  public:
    /// Counts one more handle, unless the account is full.
    [[nodiscard]]
    auto try_charge() -> bool;

    /// Gives back the count of a handle that is going.
    auto refund() -> void;

    [[nodiscard]]
    auto live() const -> u32 {
        return m_live.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<u32> m_live{0};
};

/// One entry in a handle table: an object, the rights this entry grants over
/// it, and which table it belongs to.
///
/// Rights live here, not on the object -- two handles to one channel may
/// grant different things, and a system call checks the handle it was given.
///
/// Handles live in a single system-wide arena of equal-sized slots, and that
/// is what makes a handle value possible: a slot's address and its index are
/// one arithmetic step apart, so a small number can name a Handle with no
/// per-process map in between. A Handle is therefore only ever created by
/// make()/clone() and only ever owned through a ustl::Box, whose Disposer
/// returns the slot to the arena.
class Handle final {
    using Self = Handle;

  public:
    /// Returns a destroyed Handle's slot to the arena. Box runs ~Handle()
    /// first; this only reclaims the storage, per ustl's Disposer contract.
    struct Disposer {
        auto operator()(Handle *handle) const noexcept -> void;
    };

    /// Whose quota a new handle counts in.
    enum class Charge : u8 {
        /// The calling process's. On a kernel thread there is none, and it counts in nobody's.
        CurrentProcess,
        /// Nobody's: for a handle the kernel makes on its own account while it runs on the thread
        /// of a process that does not get it, as an exception's is made on the faulting thread for
        /// the handler. That process must not be refused its exception for being at its quota.
        Nobody,
    };

    /// Turns the kernel's own holder of an object into a handle.
    ///
    /// Returns:
    ///   - the handle, in |kernel_handle|'s place in the object's count.
    ///   - an empty box: |kernel_handle| is empty, the process is at its quota, or the arena is
    ///     full. |kernel_handle| is dropped then, as the holder it is.
    static auto make(KernelHandle<Dispatcher> kernel_handle, Rights rights,
                     Charge charge = Charge::CurrentProcess) -> ustl::Box<Self>;

    /// Makes one more handle to |dispatcher|, an object that others hold.
    ///
    /// Behavior: a handle that is dropped again leaves the object as it was: it is told of its last
    /// holder only.
    ///
    /// Returns:
    ///   - the handle, one more in the object's count.
    ///   - an empty box: the process is at its quota, the arena is full, or the object has lost its
    ///     last holder. A task has not: it lives on without one.
    static auto make_from_existing(ustl::Arc<Dispatcher> dispatcher, Rights rights,
                                   Charge charge = Charge::CurrentProcess) -> ustl::Box<Self>;

    /// A second handle to the object |source| names, with |rights|, which the caller has already
    /// checked are no more than |source| grants, charged to the current process. Empty when that
    /// process is at its quota or the arena is exhausted. |source| must still be in its table,
    /// under that table's lock, for the whole call: the clone takes its reference to the object
    /// from |source|, and a close in between would give its slot back to the arena, where a new
    /// handle (possibly to another object) may already live, and would have run on_zero_handles()
    /// had |source| been the last handle. HandleTable::duplicate() is the caller that honours this.
    static auto clone(Self const &source, Rights rights) -> ustl::Box<Self>;

    /// Makes a derived handle from |source| pointing to |target| with |rights| and |badge|.
    ///
    /// Behavior: charged to the current process, so objects whose mint yields another object (an
    /// EventRing yielding its endpoint) keep the same quota and badge rules.
    static auto mint(Self const &source, ustl::Arc<Dispatcher> target, Rights rights,
                     ustl::Arc<Badge> badge) -> ustl::Box<Self>;

    /// The handle that takes |source|'s place, with rights the kernel chooses, which may be more
    /// than |source| grants: the same object under the same badge. |source| is the caller's, out
    /// of its table.
    static auto replace(Self const &source, Rights rights) -> ustl::Box<Self>;

    /// The live handle whose base value is |base_value|, if there is one.
    ///
    /// Two of the five checks a handle value passes (handle-lookup.md): the
    /// index must be inside the backed part of the arena, and the slot must
    /// currently hold a handle with exactly this base value -- which a value
    /// kept past its handle's close does not, because the slot's generation
    /// has moved on. Which table the handle belongs to is the caller's check.
    [[nodiscard]]
    static auto from_base_value(u32 base_value) -> Self *;

    /// Drops this holder of the object: the last handle to go tells the
    /// object it has no holders left (on_zero_handles()).
    ~Handle();

    [[nodiscard]]
    auto dispatcher() const -> ustl::Arc<Dispatcher> const & {
        return m_dispatcher;
    }

    /// The same object, reachable as the mutable thing it is. Two overloads
    /// for the reason KernelHandle::dispatcher() has two: ustl::Rc makes the
    /// pointee of a const Arc const, and every dispatcher method that matters
    /// -- cancel(), update_state() -- changes the object.
    [[nodiscard]]
    auto dispatcher() -> ustl::Arc<Dispatcher> & {
        return m_dispatcher;
    }

    [[nodiscard]]
    auto rights() const -> Rights {
        return m_rights;
    }

    /// Whether this handle grants every right in |desired|.
    [[nodiscard]]
    auto has_rights(Rights const desired) const -> bool {
        return (m_rights & desired) == desired;
    }

    /// Takes away every right |rights| does not name.
    ///
    /// Behavior: the handle stays what it was otherwise: the same object, badge, account and slot.
    ///
    /// Pre:
    ///   - the handle is in no table, and grants |rights|.
    auto narrow(Rights rights) -> void;

    /// Empty for a handle no badged mint made.
    [[nodiscard]]
    auto badge() const -> ustl::Arc<Badge> const & {
        return m_badge;
    }

    /// Whether the handle's badge has been revoked. Such a handle answers to nothing but being
    /// closed or consumed (HandleTable::lookup_locked()).
    [[nodiscard]]
    auto is_revoked() const -> bool {
        return m_badge && m_badge->is_revoked();
    }

    [[nodiscard]]
    auto base_value() const -> u32 {
        return m_base_value;
    }

    /// The koid of the table this handle is in, or zero while it is in none.
    [[nodiscard]]
    auto table_koid() const -> KoId {
        return m_table_koid.load(std::memory_order_relaxed);
    }

    auto set_table_koid(KoId const koid) -> void {
        m_table_koid.store(koid, std::memory_order_relaxed);
    }

    Handle(Handle const &) = delete ("a handle is its slot of the arena");
    auto operator=(Handle const &) -> Handle & = delete ("a handle is its slot of the arena");

  private:
    Handle(ustl::Arc<Dispatcher> dispatcher, Rights rights, u32 base_value,
           ustl::Arc<HandleAccount> account, ustl::Arc<Badge> badge);

    /// What every new handle needs besides its object: a slot of the arena, and room in an account.
    /// Given back as it goes, unless a handle was built on it.
    class Reservation;

    /// Makes one more holder of |dispatcher|, for the functions above that do not take one over.
    static auto make_counted(ustl::Arc<Dispatcher> dispatcher, Rights rights, Charge charge,
                             ustl::Arc<Badge> badge) -> ustl::Box<Self>;

    std::atomic<KoId> m_table_koid;
    ustl::Arc<Dispatcher> m_dispatcher;

    /// The process that created this handle, as the account it is charged
    /// to; empty for a handle the kernel made on its own behalf.
    ustl::Arc<HandleAccount> m_account;
    ustl::Arc<Badge> m_badge;
    /// Changed by narrow() alone, when no table lends the handle out.
    Rights m_rights;
    u32 const m_base_value;

    /// Links this handle into the one HandleTable it is in. Guarded by that
    /// table's lock.
    ustl::collections::intrusive::ListMemberHook<> m_table_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_table_hook, TableOption);

  public:
    USTL_DECLARE_LIST(Self, TableList, TableOption);
};

/// The kernel's own holder of an object: counted like a handle, in no table,
/// and with no rights, since no program reaches the object through it.
///
/// Dropping the last holder is the object losing it, whether it was this or a
/// program's handle. So an object that never reached a program (one end of a
/// channel whose other end was handed out, dropped on an error path) still
/// tells its peer, which may be waiting on PEER_CLOSED.
///
/// Made by Dispatcher::adopt_new() alone. It does not come from a pointer or an
/// Arc: a plain reference says nothing about who holds the object, and a second
/// holder made from one would announce an end that has not come.
template <typename T>
class KernelHandle final {
    using Self = KernelHandle;

  public:
    KernelHandle() = default;

    /// Takes over the holder |other| is, which names a more derived class or the same one.
    template <typename U>
        requires std::convertible_to<U *, T *>
    FORCE_INLINE
    KernelHandle(KernelHandle<U> &&other)
        : m_dispatcher(other.take()) {}

    FORCE_INLINE
    KernelHandle(Self &&other)
        : m_dispatcher(other.take()) {}

    FORCE_INLINE
    auto operator=(Self &&other) -> Self & {
        if (this != &other) {
            reset();
            m_dispatcher = other.take();
        }
        return *this;
    }

    FORCE_INLINE
    ~KernelHandle() {
        reset();
    }

    /// The object, or an empty Arc.
    ///
    /// Behavior: a copy of it is a plain reference, and no holder. Two overloads, because ustl::Rc
    /// passes constness on through `operator->`, and every dispatcher method that matters changes
    /// the object.
    FORCE_INLINE
    auto dispatcher() const -> ustl::Arc<T> const & {
        return m_dispatcher;
    }

    FORCE_INLINE
    auto dispatcher() -> ustl::Arc<T> & {
        return m_dispatcher;
    }

    /// Lets go of the object, which is told if this was its last holder.
    FORCE_INLINE
    auto reset() -> void {
        if (auto dropped = take()) {
            static_cast<Dispatcher &>(*dropped).drop_holder();
        }
    }

    KernelHandle(KernelHandle const &) =
        delete ("a copy would be a holder nobody counted: move it");
    auto operator=(KernelHandle const &)
        -> KernelHandle & = delete ("a copy would be a holder nobody counted: move it");

  private:
    friend class Dispatcher;
    friend class Handle;
    template <typename U>
    friend class KernelHandle;

    /// Of an object whose count has this holder in it already.
    FORCE_INLINE
    explicit KernelHandle(ustl::Arc<T> counted)
        : m_dispatcher(std::move(counted)) {}

    /// Gives up the object with its place in the count, which the caller takes over.
    [[nodiscard]]
    FORCE_INLINE
    auto take() -> ustl::Arc<T> {
        return std::move(m_dispatcher);
    }

    ustl::Arc<T> m_dispatcher;
};

template <typename T>
auto Dispatcher::adopt_new(ustl::Arc<T> fresh) -> KernelHandle<T> {
    static_assert(std::derived_from<T, Dispatcher>, "only a dispatcher has holders");
    if (fresh) {
        static_cast<Dispatcher &>(*fresh).take_first_holder();
    }
    return KernelHandle<T>(std::move(fresh));
}

} // namespace ours::object

#endif // #ifndef OURS_OBJECT_HANDLE_HPP