/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_RC_HPP
#define USTL_RC_HPP 1

#include <ustl/detail/deallocate.hpp>

#include <atomic>
#include <type_traits>
#include <utility>

#include <cstddef>
#include <cstdint>

namespace ustl {

namespace sync {
    /// Threading policy: reference counting uses `std::atomic` counters with
    /// release/acquire synchronization. Safe to share across CPUs.
    struct ThreadSafePolicy {};

    /// Threading policy: reference counting uses a plain non-atomic integer
    /// counter (no `<atomic>` operations at all). Must not be shared between
    /// threads; zero atomic overhead. This is the default (`Rc<T>`).
    struct SingleThreadedPolicy {};
} // namespace sync

namespace detail {
    /// Whether the policy requires atomic counting. `RefCounted` dispatches on
    /// this at compile time (`if constexpr`): the thread-safe policy counts
    /// with `std::atomic`, the single-threaded policy with a plain integer.
    template <typename Policy>
    struct IsThreadSafe: std::bool_constant<std::is_same_v<Policy, sync::ThreadSafePolicy>> {};

    /// Whether T takes over payload destruction on its last strong release: it
    /// declares a public `static auto rc_destroy(T *) noexcept -> void`.
    template <typename T>
    concept HasRcDestroy = requires(T *object) {
        { T::rc_destroy(object) } noexcept;
    };

    /// Whether T takes over the end of its own last release: it declares a
    /// public `static auto rc_recycle(T *) noexcept -> void`. See
    /// `RefCounted::release()`.
    template <typename T>
    concept HasRcRecycle = requires(T *object) {
        { T::rc_recycle(object) } noexcept;
    };

    /// The threading policy of a `RefCounted`-derived type, or `void` when T is
    /// not ref-counted. Inherited by derived classes through the base alias.
    template <typename T>
    struct ThreadPolicyOf {
        using Type = void;
    };
    template <typename T>
        requires requires { typename T::ThreadPolicy; }
    struct ThreadPolicyOf<T> {
        using Type = typename T::ThreadPolicy;
    };
} // namespace detail

template <typename T, typename Policy>
class Weak;

template <typename T, typename Policy>
class Rc;

/// Intrusive reference counter embedded in the object.
///
/// The object carries BOTH a strong count (owners of type `Rc<T>`) and a weak
/// count (observers of type `Weak<T>`), so payload destruction and storage
/// reclamation are decoupled:
///
///   1. when the last strong reference is released, the payload is destroyed
///      (`~T()`, or `T::rc_destroy(this)` when `HasRcDestroy<T>` holds);
///   2. only when the last weak reference is also released is the storage
///      reclaimed through the deallocator (default: nested `T::Disposer` or
///      `operator delete`).
///
/// A `Weak<T>` therefore keeps the storage (and the counters) alive, which is
/// what makes `Weak::lock()` race-free: it atomically re-acquires a strong
/// reference iff the strong count is non-zero.
///
/// Counters are selected by the threading policy via compile-time tag dispatch
/// (`if constexpr` on `detail::IsThreadSafe<Policy>::value`): `ThreadSafePolicy`
/// counts with `std::atomic<std::uint32_t>`, `SingleThreadedPolicy` counts with
/// a plain `std::uint32_t` and performs no atomic operations at all. All strong
/// owners share one collective implicit weak reference (acquired on 0 -> 1 and
/// released by `rc_finish()` after payload destruction), so cloning and
/// non-final dropping of `Rc`/`Arc` touch only `m_strong` (one atomic RMW).
///
/// With `ThreadSafePolicy`: increments use `std::memory_order_relaxed` (the
/// caller already holds a reference that keeps the object alive); decrements
/// that may reach zero use `acq_rel` (release the object's state, then acquire
/// before destruction or reclamation); `lock_strong()` uses an acquire CAS so a
/// successful upgrade sees the object's state published by the previous owner's
/// release. With `SingleThreadedPolicy` a single thread is naturally ordered.
///
/// Note: after the payload is destroyed, the counters are accessed through the
/// still-allocated storage. This is the standard "reference counting with
/// deferred reclamation" idiom: the counter fields are trivially destructible
/// and the storage is guaranteed to be alive by the invariant
/// `weak_count == 0 ⟹ no Rc and no Weak`.
template <typename T, typename Policy = sync::SingleThreadedPolicy>
class RefCounted {
    using Count = std::conditional_t<detail::IsThreadSafe<Policy>::value,
                                     std::atomic<std::uint32_t>, std::uint32_t>;
    static constexpr std::uint32_t MAX_REFCOUNT = 0x7FFF'FFFFU;

  public:
    using ThreadPolicy = Policy;

    RefCounted() noexcept = default;
    RefCounted(RefCounted const &) = delete;
    auto operator=(RefCounted const &) -> RefCounted & = delete;

    /// Takes one strong reference.
    ///
    /// Behavior: all strong references share one implicit weak reference acquired on 0 -> 1 and
    /// released in `rc_finish()`, so subsequent retains touch only `m_strong`; traps if invoked on
    /// a dying object (`strong == 0 && weak != 0`) or on refcount overflow.
    auto retain() noexcept -> void {
        auto const prev = strong_add();
        if (prev == 0) {
            if (weak_count() != 0) {
                __builtin_trap();
            }
            auto _ = weak_add();
            return;
        }
        if (prev >= MAX_REFCOUNT) {
            __builtin_trap();
        }
    }

    /// Whether the last owner has let go and the destructor has not finished:
    /// a strong count of zero with the owners' weak reference still held. False
    /// for an object nobody has owned yet, which has neither. Only the answer
    /// for a caller that keeps the storage alive some other way.
    [[nodiscard]]
    auto is_dying() const noexcept -> bool {
        return strong_count() == 0 && weak_count() != 0;
    }

    /// Drop one strong reference. The payload is destroyed when the count
    /// reaches zero; the storage is reclaimed only when the weak count also
    /// reaches zero (see `release_weak`).
    ///
    /// A T that declares `static auto rc_recycle(T *) noexcept -> void` takes
    /// that moment over: when the strong count reaches zero, release() hands
    /// the object to rc_recycle() instead, and rc_recycle() owes it exactly
    /// one rc_finish() -- now, or later, but on a live object nobody else can
    /// reach any more. It exists because an object whose destructor drops
    /// the last reference to another such object, and so on down a chain the
    /// program built, recurses once per link on whatever stack released the
    /// first one; with the hook, a type can defer the next link instead of
    /// recursing into it.
    auto release() noexcept -> void {
        if (strong_sub()) {
            if constexpr (detail::HasRcRecycle<T>) {
                T::rc_recycle(static_cast<T *>(this));
            } else {
                rc_finish();
            }
        }
    }

    auto retain_weak() noexcept -> void {
        if (weak_add() >= MAX_REFCOUNT) {
            __builtin_trap();
        }
    }

    /// Drop one weak reference. Reclaims the storage when both counts are zero.
    auto release_weak() noexcept -> void {
        if (weak_sub()) {
            reclaim();
        }
    }

    /// Upgrade a weak reference: acquire a strong reference if and only if the
    /// object is still alive (strong count > 0). The caller must hold a weak
    /// reference, which guarantees the storage stays alive during the
    /// operation. On success the caller owns one strong reference and must
    /// pair it with `release()`.
    [[nodiscard]]
    auto lock_strong() noexcept -> bool {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            auto expected = m_strong.load(std::memory_order_relaxed);
            for (;;) {
                if (expected == 0) {
                    return false;
                }
                if (expected >= MAX_REFCOUNT) {
                    __builtin_trap();
                }
                if (m_strong.compare_exchange_weak(expected, expected + 1,
                                                   std::memory_order_acquire,
                                                   std::memory_order_relaxed)) {
                    return true;
                }
            }
        } else {
            if (m_strong == 0) {
                return false;
            }
            if (m_strong >= MAX_REFCOUNT) {
                __builtin_trap();
            }
            ++m_strong;
            return true;
        }
    }

    [[nodiscard]]
    auto strong_count() const noexcept -> std::size_t {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_strong.load(std::memory_order_acquire);
        }
        return m_strong;
    }

    [[nodiscard]]
    auto weak_count() const noexcept -> std::size_t {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_weak.load(std::memory_order_acquire);
        }
        return m_weak;
    }

  protected:
    /// The rest of a last release: destroys the payload, then drops the weak
    /// reference the strong owners held, reclaiming the storage if that was
    /// the last one. release() calls it directly unless T declares
    /// rc_recycle(), which must call it instead -- once, and never on an object
    /// with a strong reference outstanding.
    auto rc_finish() noexcept -> void {
        destroy();
        if (weak_sub()) {
            reclaim();
        }
    }

    /// Non-virtual destructor: non-polymorphic `RefCounted` types pay no vtable
    /// overhead. A polymorphic hierarchy declares `virtual ~Base()` on its own
    /// base class (so `destroy()`'s `static_cast<T *>(this)->~T()` dispatches
    /// virtually), or supplies a static `rc_destroy(T *)` hook.
    ~RefCounted() noexcept = default;

  private:
    /// The count before the addition.
    auto strong_add() noexcept -> std::uint32_t {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_strong.fetch_add(1, std::memory_order_relaxed);
        } else {
            return m_strong++;
        }
    }

    /// true when the strong count became zero.
    auto strong_sub() noexcept -> bool {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_strong.fetch_sub(1, std::memory_order_acq_rel) == 1;
        }
        return --m_strong == 0;
    }

    auto weak_add() noexcept -> std::uint32_t {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_weak.fetch_add(1, std::memory_order_relaxed);
        } else {
            return m_weak++;
        }
    }

    /// true when the weak count became zero.
    auto weak_sub() noexcept -> bool {
        if constexpr (detail::IsThreadSafe<Policy>::value) {
            return m_weak.fetch_sub(1, std::memory_order_acq_rel) == 1;
        }
        return --m_weak == 0;
    }

    auto destroy() noexcept -> void {
        if constexpr (detail::HasRcDestroy<T>) {
            T::rc_destroy(static_cast<T *>(this));
        } else {
            static_cast<T *>(this)->~T();
        }
    }

    auto reclaim() noexcept -> void {
        // Adjust back to the complete T object: under multiple inheritance
        // RefCounted<T> may sit at a non-zero offset inside T.
        detail::default_deallocate<T>(static_cast<T *>(this));
    }

    Count m_strong{};
    Count m_weak{};
};

/// Intrusive reference-counted smart pointer (strong ownership).
///
/// `Policy` is carried for API symmetry with `RefCounted` and to express intent
/// (`Rc<T, sync::SingleThreadedPolicy>`); the authoritative policy is the one
/// the object's `RefCounted` base was instantiated with, because the counters
/// live in the object itself.
template <typename T, typename Policy = sync::SingleThreadedPolicy>
class Rc final {
    template <typename, typename>
    friend class Rc;
    template <typename, typename>
    friend class Weak;

  public:
    using Element = T;
    using Ptr = T const *;
    using PtrMut = T *;

    constexpr Rc() noexcept = default;
    constexpr Rc(std::nullptr_t) noexcept {}

    /// Adopt an externally allocated object. The object must have been created
    /// with a zero strong count (the normal case: allocated with `new (alloc_flags) T`
    /// or from an object cache, or a raw singleton), and this call turns it
    /// into one strong owner.
    explicit Rc(T *pointer) noexcept : m_pointer(pointer) {
        static_assert(std::is_same_v<typename detail::ThreadPolicyOf<T>::Type, Policy>,
                      "policy mismatch: single-threaded objects use Rc<T>, "
                      "thread-safe (cross-CPU) objects use Arc<T> (= Rc<T, ThreadSafePolicy>)");
        retain();
    }

    /// Named form of the adopting constructor.
    static auto adopt(T *pointer) noexcept -> Rc {
        return Rc(pointer);
    }

    /// Re-wraps a pointer returned by `into_raw()` without incrementing the
    /// strong count.
    ///
    /// Behavior: returns an empty `Rc` when |pointer| is null.
    ///
    /// Pre:
    ///   - |pointer|, if non-null, carries one strong reference previously
    ///     released by `into_raw()`.
    [[nodiscard]]
    static auto from_raw(T *pointer) noexcept -> Rc {
        static_assert(std::is_same_v<typename detail::ThreadPolicyOf<T>::Type, Policy>,
                      "policy mismatch: single-threaded objects use Rc<T>, "
                      "thread-safe (cross-CPU) objects use Arc<T> (= Rc<T, ThreadSafePolicy>)");
        return from_locked(pointer);
    }

    /// A strong reference to an object that may already have lost its last
    /// one: an empty Rc if it has, which is the answer a caller must be ready
    /// for. The way to take a reference from a bare pointer whose owners the
    /// caller cannot see, such as a node found on an intrusive list; adopt()
    /// there would stop the program if the object is being destroyed.
    ///
    /// The storage must stay allocated for the call, which is the caller's to
    /// guarantee: an object whose destructor is waiting on a lock the caller
    /// holds does, and one that may already be freed does not.
    [[nodiscard]]
    static auto try_adopt(T *pointer) noexcept -> Rc {
        static_assert(std::is_same_v<typename detail::ThreadPolicyOf<T>::Type, Policy>,
                      "policy mismatch: single-threaded objects use Rc<T>, "
                      "thread-safe (cross-CPU) objects use Arc<T> (= Rc<T, ThreadSafePolicy>)");
        Rc result;
        if (pointer->lock_strong()) {
            result.m_pointer = pointer;
        }
        return result;
    }

    Rc(Rc const &other) noexcept : m_pointer(other.m_pointer) {
        retain();
    }
    Rc(Rc &&other) noexcept : m_pointer(std::exchange(other.m_pointer, nullptr)) {}

    /// Upcast from `Rc<U>` (U derived from T). Compile-time safe: only enabled
    /// when `U*` converts to `T*` without a downcast.
    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    Rc(Rc<U, Policy> const &other) noexcept : m_pointer(static_cast<T *>(other.m_pointer)) {
        retain();
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    Rc(Rc<U, Policy> &&other) noexcept : m_pointer(static_cast<T *>(other.m_pointer)) {
        other.m_pointer = nullptr;
    }

    ~Rc() {
        release();
    }

    auto operator=(Rc const &other) noexcept -> Rc & {
        if (this != &other) {
            if (other.m_pointer) {
                other.m_pointer->retain();
            }
            if (m_pointer) {
                m_pointer->release();
            }
            m_pointer = other.m_pointer;
        }
        return *this;
    }

    auto operator=(Rc &&other) noexcept -> Rc & {
        if (this != &other) {
            if (m_pointer) {
                m_pointer->release();
            }
            m_pointer = std::exchange(other.m_pointer, nullptr);
        }
        return *this;
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    auto operator=(Rc<U, Policy> const &other) noexcept -> Rc & {
        if (other.m_pointer) {
            static_cast<T *>(other.m_pointer)->retain();
        }
        if (m_pointer) {
            m_pointer->release();
        }
        m_pointer = static_cast<T *>(other.m_pointer);
        return *this;
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    auto operator=(Rc<U, Policy> &&other) noexcept -> Rc & {
        if (m_pointer) {
            m_pointer->release();
        }
        m_pointer = static_cast<T *>(other.m_pointer);
        other.m_pointer = nullptr;
        return *this;
    }

    auto operator=(std::nullptr_t) noexcept -> Rc & {
        reset();
        return *this;
    }

    auto reset() noexcept -> void {
        release();
    }

    template <typename U>
    auto reset(U *pointer) noexcept -> void {
        if (pointer) {
            static_cast<T *>(pointer)->retain();
        }
        if (m_pointer) {
            m_pointer->release();
        }
        m_pointer = static_cast<T *>(pointer);
    }

    /// Transfer the strong reference to a raw pointer without touching the
    /// counter: the object stays alive until the transferred reference is
    /// re-wrapped (with `from_raw`) or deliberately leaked.
    [[nodiscard]]
    auto into_raw() noexcept -> T * {
        return std::exchange(m_pointer, nullptr);
    }

    /// Create a non-owning weak reference to the same object.
    [[nodiscard]]
    auto downgrade() const noexcept -> Weak<T, Policy>;

    [[nodiscard]]
    auto use_count() const noexcept -> std::size_t {
        if (m_pointer) {
            return m_pointer->strong_count();
        }
        return 0;
    }

    [[nodiscard]]
    auto is_unique() const noexcept -> bool {
        return use_count() == 1;
    }

    /// Mutable access only when this is the sole owner; otherwise nullptr.
    /// Unlike a bare `is_unique()` + `as_ptr_mut()` check, this cannot be
    /// raced by a copy of this very handle on the same thread.
    [[nodiscard]]
    auto try_get_mut() noexcept -> T * {
        if (is_unique()) {
            return m_pointer;
        }
        return nullptr;
    }

    [[nodiscard]]
    auto as_ptr() const noexcept -> T const * {
        return m_pointer;
    }
    [[nodiscard]]
    auto as_ptr_mut() noexcept -> T * {
        return m_pointer;
    }
    [[nodiscard]]
    auto as_ref() const noexcept -> T const & {
        return *m_pointer;
    }
    [[nodiscard]]
    auto as_ref_mut() noexcept -> T & {
        return *m_pointer;
    }

    [[nodiscard]]
    auto operator->() const noexcept -> T const * {
        return m_pointer;
    }
    [[nodiscard]]
    auto operator->() noexcept -> T * {
        return m_pointer;
    }
    [[nodiscard]]
    auto operator*() const noexcept -> T const & {
        return *m_pointer;
    }
    [[nodiscard]]
    auto operator*() noexcept -> T & {
        return *m_pointer;
    }

    explicit constexpr operator bool() const noexcept {
        return m_pointer != nullptr;
    }

    friend auto operator==(Rc const &left, Rc const &right) noexcept -> bool {
        return left.m_pointer == right.m_pointer;
    }
    friend auto operator==(Rc const &left, std::nullptr_t) noexcept -> bool {
        return left.m_pointer == nullptr;
    }

  private:
    static auto from_locked(T *pointer) noexcept -> Rc {
        Rc rc;
        rc.m_pointer = pointer;
        return rc;
    }

    auto retain() const noexcept -> void {
        if (m_pointer) {
            m_pointer->retain();
        }
    }

    auto release() noexcept -> void {
        if (auto *pointer = std::exchange(m_pointer, nullptr)) {
            pointer->release();
        }
    }

    T *m_pointer = nullptr;
};

/// Non-owning observer. The object's storage is kept alive by the weak count,
/// so `lock()`/`upgrade()` are race-free.
template <typename T, typename Policy = sync::SingleThreadedPolicy>
class Weak final {
    template <typename, typename>
    friend class Weak;
    template <typename, typename>
    friend class Rc;

  public:
    using Element = T;
    using Ptr = T const *;

    constexpr Weak() noexcept = default;
    constexpr Weak(std::nullptr_t) noexcept {}

    Weak(Weak const &other) noexcept : m_pointer(other.m_pointer) {
        retain_weak();
    }
    Weak(Weak &&other) noexcept : m_pointer(std::exchange(other.m_pointer, nullptr)) {}

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    Weak(Weak<U, Policy> const &other) noexcept : m_pointer(static_cast<T *>(other.m_pointer)) {
        retain_weak();
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    Weak(Weak<U, Policy> &&other) noexcept : m_pointer(static_cast<T *>(other.m_pointer)) {
        other.m_pointer = nullptr;
    }

    ~Weak() {
        release_weak();
    }

    auto operator=(Weak const &other) noexcept -> Weak & {
        if (this != &other) {
            if (other.m_pointer) {
                other.m_pointer->retain_weak();
            }
            if (m_pointer) {
                m_pointer->release_weak();
            }
            m_pointer = other.m_pointer;
        }
        return *this;
    }

    auto operator=(Weak &&other) noexcept -> Weak & {
        if (this != &other) {
            if (m_pointer) {
                m_pointer->release_weak();
            }
            m_pointer = std::exchange(other.m_pointer, nullptr);
        }
        return *this;
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    auto operator=(Weak<U, Policy> const &other) noexcept -> Weak & {
        if (other.m_pointer) {
            static_cast<T *>(other.m_pointer)->retain_weak();
        }
        if (m_pointer) {
            m_pointer->release_weak();
        }
        m_pointer = static_cast<T *>(other.m_pointer);
        return *this;
    }

    template <typename U>
        requires(std::is_convertible_v<U *, T *> && !std::is_same_v<U, T>)
    auto operator=(Weak<U, Policy> &&other) noexcept -> Weak & {
        if (m_pointer) {
            m_pointer->release_weak();
        }
        m_pointer = static_cast<T *>(other.m_pointer);
        other.m_pointer = nullptr;
        return *this;
    }

    /// Try to obtain a strong reference; empty when the object is gone.
    [[nodiscard]]
    auto lock() const noexcept -> Rc<T, Policy> {
        if (m_pointer && m_pointer->lock_strong()) {
            return Rc<T, Policy>::from_locked(m_pointer);
        }
        return {};
    }

    [[nodiscard]]
    auto upgrade() const noexcept -> Rc<T, Policy> {
        return lock();
    }

    [[nodiscard]]
    auto expired() const noexcept -> bool {
        return m_pointer == nullptr || m_pointer->strong_count() == 0;
    }

    [[nodiscard]]
    auto use_count() const noexcept -> std::size_t {
        if (m_pointer) {
            return m_pointer->strong_count();
        }
        return 0;
    }

    [[nodiscard]]
    auto as_ptr() const noexcept -> T const * {
        return m_pointer;
    }

    friend auto operator==(Weak const &left, Weak const &right) noexcept -> bool {
        return left.m_pointer == right.m_pointer;
    }
    friend auto operator==(Weak const &left, std::nullptr_t) noexcept -> bool {
        return left.m_pointer == nullptr;
    }

  private:
    explicit Weak(T *pointer) noexcept : m_pointer(pointer) {
        static_assert(
            std::is_same_v<typename detail::ThreadPolicyOf<T>::Type, Policy>,
            "policy mismatch: use Weak<T> for Rc<T>, Weak<T, ThreadSafePolicy> for Arc<T>");
        retain_weak();
    }

    auto retain_weak() noexcept -> void {
        if (m_pointer) {
            m_pointer->retain_weak();
        }
    }

    auto release_weak() noexcept -> void {
        if (auto *pointer = std::exchange(m_pointer, nullptr)) {
            pointer->release_weak();
        }
    }

    T *m_pointer = nullptr;
};

/// Thread-safe reference-counted pointer (`Arc`): atomic counting, safe to
/// share across CPUs. The default `Rc<T>` uses single-threaded policy; pick
/// `Arc` when the object is shared between threads.
template <typename T>
using Arc = Rc<T, sync::ThreadSafePolicy>;

/// Adopt a raw pointer (incrementing re-wrap). `T` is explicit; `Policy` is
/// optional (defaults to the single-threaded `Rc`); `U` is deduced.
template <typename T, typename Policy = sync::SingleThreadedPolicy, typename U>
[[nodiscard]]
auto adopt(U *pointer) noexcept -> Rc<T, Policy> {
    return Rc<T, Policy>(static_cast<T *>(pointer));
}

template <typename T, typename U, typename Policy>
[[nodiscard]]
auto adopt(Rc<U, Policy> const &pointer) noexcept -> Rc<T, Policy> {
    return Rc<T, Policy>(pointer);
}

template <typename T, typename U, typename Policy>
[[nodiscard]]
auto adopt(Rc<U, Policy> &&pointer) noexcept -> Rc<T, Policy> {
    return Rc<T, Policy>(std::move(pointer));
}

/// Compile-time safe upcast.
template <typename T, typename U, typename Policy>
[[nodiscard]]
auto upcast(Rc<U, Policy> const &pointer) noexcept -> Rc<T, Policy> {
    return Rc<T, Policy>(pointer);
}

template <typename T, typename U, typename Policy>
[[nodiscard]]
auto upcast(Rc<U, Policy> &&pointer) noexcept -> Rc<T, Policy> {
    return Rc<T, Policy>(std::move(pointer));
}

template <typename T, typename Policy>
auto Rc<T, Policy>::downgrade() const noexcept -> Weak<T, Policy> {
    return Weak<T, Policy>(m_pointer);
}

} // namespace ustl

#endif // USTL_RC_HPP
