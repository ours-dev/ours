/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_CLOCK_EVENT_DEVICE_HPP
#define OURS_TIME_CLOCK_EVENT_DEVICE_HPP 1

#include <ours/chrono.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/time/types.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <concepts>
#include <utility>

#include <gktl/canary.hpp>
#include <gktl/vtable_packer.hpp>
#include <lockdep/lock_class.hpp>
#include <mtl/ratio.hpp>
#include <ustl/function/function_ref.hpp>
#include <ustl/mem/container_of.hpp>
#include <ustl/traits/invoke_args.hpp>
#include <ustl/util/enum_bits.hpp>
#include <ustl/util/type_list.hpp>

namespace ours::time {
class ClockEventDevice {
    using Self = ClockEventDevice;

  public:
    /// Runs in the device's interrupt handler, so it must not allocate. Stored as a trivially
    /// copyable `{fn, ctx}` pair guarded by a leaf spinlock so it can be replaced or detached
    /// safely from any CPU without tearing.
    struct EventHandler {
        using Fn = auto (*)(void *) -> void;

        Fn fn = nullptr;
        void *ctx = nullptr;

        [[nodiscard]]
        constexpr explicit operator bool() const noexcept {
            return fn != nullptr;
        }
    };

    enum class Mode : u8 {
        Detached,
        Shutdown,
        Periodic,
        Oneshot,
        OneshotStopped,
    };

    enum class Feature : u8 {
        None,
        Periodic = 0_bit,
        Oneshot = 1_bit,
        TimePoint = 2_bit,

        /// The hardware belongs to one CPU and interrupts only it (the local APIC timer), and the
        /// device's mask names exactly that CPU. The device says so, not its mask: on a one-CPU
        /// machine the mask of a device every CPU shares (the PIT, the HPET) also names exactly one
        /// CPU.
        PerCpu = 3_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Feature);

    /// What program_event() does with a deadline it cannot meet, one that has already passed or
    /// that the device refuses as too close. The two callers want opposite things, so it is the
    /// caller's choice.
    enum class LateDeadline : u8 {
        /// Arms the soonest interrupt the hardware can deliver instead: for a caller that only
        /// wants to be interrupted about a missed deadline as soon as possible, the timer queue,
        /// which then runs whatever has expired.
        Force,

        /// Arms nothing and returns Status::TimeOut: for a caller with something cheaper to do with
        /// a missed deadline, the emulated periodic tick, which counts the missed period in place
        /// and moves on to the next.
        Reject,
    };

    struct Vtable;

    /// How good a tick source this device is, relative to the others on the same CPU;
    /// TickDevice::check_new_device() picks the highest. The x86 drivers rate the PIT 110, the
    /// local APIC timer 100 and the HPET 120. Only the order matters, and only among devices that
    /// may compete for the same CPU: a per-CPU device wins over a global one regardless of rating
    /// (TickDevice::check_preferred()).
    using Rating = u32;

    /// Registers |self| as a device whose counter ticks at |freq| Hz and can be programmed between
    /// |min_delta| and |max_delta| ticks ahead, then offers it to this CPU's TickDevice. Returns
    /// nothing: whether this CPU takes the device is the TickDevice's choice, a device that lacks a
    /// method its features claim is a driver bug refused with a message and an assertion, and a
    /// device that fails to start is logged here.
    static auto enroll(Self &self, usize freq, Ticks min_delta, Ticks max_delta) -> void;

    /// |cpumask| is the set of CPUs this device can interrupt; null means "any" and is replaced
    /// with cpu_possible_mask() at enrollment. A per-CPU device (the local APIC timer) says so with
    /// Feature::PerCpu and passes a mask holding exactly its own CPU; enroll() refuses a device
    /// that claims the feature with any other mask.
    ClockEventDevice(char const *name, Vtable const *, Feature, Rating, CpuMask const *);

    ~ClockEventDevice() = default;

    /// Configure the clock event device with the specified frequency and delta ticks.
    auto configure(usize frequency, Ticks min_delta, Ticks max_delta) -> void;

    /// Arms the device to interrupt at |expiry| under the missed-deadline policy |late|, measuring
    /// relative ticks from |reading| when |reading| differs from `TimePoint<>::min()`.
    ///
    /// Returns:
    ///   - Status::Ok: the device accepted the programmed countdown or deadline.
    ///   - Status::BadState: the device is in `Mode::Shutdown`.
    ///   - Status::TimeOut: |expiry| had passed under `LateDeadline::Reject`, or retries failed.
    auto program_event(TimePoint<> expiry, LateDeadline late = LateDeadline::Force,
                       TimePoint<> reading = TimePoint<>::min()) -> Status;

    /// Arms the device for |expiry| using |reading| when supplied, or parks an active one-shot
    /// device in `Mode::OneshotStopped` when |expiry| is `INFINITE_TIME`.
    ///
    /// Returns:
    ///   - Status::Ok: the device was armed or parked.
    ///   - Other status: mode switching or event programming failed.
    auto arm_or_park(TimePoint<> expiry, TimePoint<> reading = TimePoint<>::min()) -> Status;

    /// Switch the clock event device to a new state and modify its work mode.
    auto switch_mode(Mode target) -> Status;

    /// Installs |handler| under the device's leaf handler lock, safe across CPUs.
    auto set_event_handler(EventHandler handler) -> void {
        Guard guard{m_handler_lock, IrqSave};
        m_event_handler = handler;
    }

    /// Clears the installed handler under the device's leaf handler lock so a straggling interrupt
    /// from a detached device finds nothing to run.
    auto clear_event_handler() -> void {
        Guard guard{m_handler_lock, IrqSave};
        m_event_handler = {};
    }

    /// Whether a handler is installed.
    [[nodiscard]]
    auto has_event_handler() const -> bool {
        Guard guard{m_handler_lock, IrqSave};
        return static_cast<bool>(m_event_handler);
    }

    FORCE_INLINE
    auto set_irqnum(VIrqNum irqnum) -> void {
        m_irqnum = irqnum;
    }

    FORCE_INLINE
    auto irqnum() const -> VIrqNum {
        return m_irqnum;
    }

    FORCE_INLINE
    auto cpumask() const -> CpuMask const & {
        return *m_cpumask;
    }

    /// For devices whose mask is only known once they are on their CPU.
    FORCE_INLINE
    auto set_cpumask(CpuMask const *cpumask) -> void {
        m_cpumask = cpumask;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto rating() const -> Rating {
        return m_rating;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto name() const -> char const * {
        return m_name;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto has_feature(Feature feature) const -> bool {
        return !!(m_feature & feature);
    }

    [[nodiscard]]
    FORCE_INLINE
    auto is_mode_detached() const -> bool {
        return m_mode == Mode::Detached;
    }

    FORCE_INLINE
    auto is_mode_oneshot() const -> bool {
        return m_mode == Mode::Oneshot;
    }

    FORCE_INLINE
    auto is_mode_oneshot_stopped() const -> bool {
        return m_mode == Mode::OneshotStopped;
    }

    FORCE_INLINE
    auto is_mode_periodic() const -> bool {
        return m_mode == Mode::Periodic;
    }

    auto handle_event() -> void {
        EventHandler handler;
        {
            Guard guard{m_handler_lock, IrqSave};
            handler = m_event_handler;
        }
        if (handler.fn != nullptr) {
            handler.fn(handler.ctx);
        }
    }

    FORCE_INLINE
    auto next_event() const -> TimePoint<> {
        return m_next_event;
    }

    /// Says this device cannot be relied on to interrupt: it refused a deadline, or would not enter
    /// a mode, after the device layer had retried. A failed device is never chosen as the
    /// replacement for another (TickDevice::pick_replacement()); a device that enrols is new and
    /// has not failed, so the choice of a newcomer (TickDevice::check_new_device()) does not ask.
    /// Only clear_failed() takes the mark back.
    ///
    /// Written by whichever CPU saw the failure, read by every CPU that picks a device. It
    /// publishes nothing else, so the accesses are relaxed: a CPU that reads it late chooses the
    /// device once more, which fails once more and marks it again.
    FORCE_INLINE
    auto mark_failed() -> void {
        m_failed.store(true, std::memory_order_relaxed);
    }

    [[nodiscard]]
    FORCE_INLINE
    auto is_failed() const -> bool {
        return m_failed.load(std::memory_order_relaxed);
    }

    /// Takes the mark back: for a test that fails a device on purpose, and for someone who knows
    /// something the kernel does not.
    FORCE_INLINE
    auto clear_failed() -> void {
        m_failed.store(false, std::memory_order_relaxed);
    }

    /// Calls |visit| on every enrolled device, in the order they enrolled, until it answers false.
    /// From any context, interrupt handlers included: it reads a table that is only ever appended
    /// to, without a lock. A device that enrols while it runs may or may not be visited.
    using Visitor = ustl::function::FunctionRef<bool(Self &device)>;
    static auto for_each_enrolled(Visitor visit) -> void;

  protected:
    friend class TickDevice;

    /// Re-arms the device as soon as it is willing to be armed, after
    /// program_event() was refused. See the definition for why.
    auto program_min_delta() -> Status;

    /// Wrappers to methods required in Vtable.
    auto set_next_event_tick(Ticks ticks) -> Status;
    auto set_next_event_time(TimePoint<> deadline) -> Status;

    auto set_mode_periodic() -> Status;
    auto set_mode_oneshot() -> Status;
    auto stop_oneshot() -> Status;

    auto resume() -> Status;
    auto suspend() -> Status;
    auto shutdown() -> Status;

    auto broadcast(CpuMask const &targets) -> Status;

    FORCE_INLINE
    auto ticks_to_time(Ticks ticks) -> Duration {
        return Duration(m_scaler.scale(ticks));
    }

    FORCE_INLINE
    auto time_to_ticks(Duration duration) -> Ticks {
        return m_scaler.inverse().scale(duration.count());
    }

    gktl::Canary m_canary;
    Vtable const *m_vtable;
    char const *m_name;
    Mode m_mode;
    Feature m_feature;
    Rating m_rating;
    VIrqNum m_irqnum;
    TimePoint<> m_next_event;

    /// Converts a duration to clock ticks.
    mtl::Ratio<u32> m_scaler;

    Ticks m_min_delta_ticks;
    Ticks m_max_delta_ticks;

    Duration m_min_delta; // ns
    Duration m_max_delta; // ns

    // TODO(SmallHuaZi): Instead of pointer of CpuMask, it is out of in
    // a bounded case that MAX_CPUS is too large.
    CpuMask const *m_cpumask;

    /// Leaf spinlock protecting the `{fn, ctx}` handler pair so cross-CPU install/detach never
    /// races with `handle_event()`. Released before invoking `handler.fn`.
    mutable lockdep::Lock<sync::SpinLock> m_handler_lock{
        lockdep::lock_class<struct ClockEventHandlerLock, lockdep::ValidationOptions::Leaf>};
    EventHandler m_event_handler TA_GUARDED(m_handler_lock);

    /// See mark_failed(). The one fact about the device that more than one CPU writes or reads, so
    /// it is an atomic of its own.
    std::atomic<bool> m_failed;

  private:
    /// Append-only intrusive singly-linked list of every enrolled device. Writers append at
    /// `ENROLLED_TAIL` under `ENROLLED_MUTEX`; readers walk locklessly from `ENROLLED_HEAD` via
    /// acquire loads (`for_each_enrolled()`), safe from interrupt context with no fixed cap.
    std::atomic<Self *> m_next_enrolled;
    static inline std::atomic<Self *> ENROLLED_HEAD{nullptr};
    static inline std::atomic<Self *> ENROLLED_TAIL{nullptr};
    static inline lockdep::Lock<sync::Mutex> ENROLLED_MUTEX{
        lockdep::lock_class<struct ClockEventDeviceLock>};
};

struct ClockEventDevice::Vtable {
    /// Packs a driver's member methods into a Vtable instance:
    ///
    ///     class YourDevice {
    ///         auto set_next_event_tick() -> void;
    ///         auto set_next_event_time() -> void;
    ///         ClockEventDevice m_clkevt;
    ///         using Packer = ClockEventDevice::Vtable::Packer<&YourDevice::m_clkevt>;
    ///         static ClockEventDevice::Vtable const VTABLE {
    ///             .set_next_event_tick = Packer::pack<&YourDevice::set_next_event_tick>();
    ///             .set_next_event_time = Packer::pack<&YourDevice::set_next_event_time>();
    ///         };
    ///     };
    template <auto Member>
    using Packer = gktl::VtablePacker<Self, Member>;

    auto (*set_next_event_tick)(ClockEventDevice *, Ticks) -> Status;
    auto (*set_next_event_time)(ClockEventDevice *, TimePoint<>) -> Status;
    auto (*set_mode_periodic)(ClockEventDevice *) -> Status;
    auto (*set_mode_oneshot)(ClockEventDevice *) -> Status;
    auto (*stop_oneshot)(ClockEventDevice *) -> Status;
    auto (*resume)(ClockEventDevice *) -> Status;
    auto (*suspend)(ClockEventDevice *) -> Status;

    auto (*shutdown)(ClockEventDevice *) -> void;
    auto (*broadcast)(ClockEventDevice *, CpuMask const &) -> void;
};

namespace priv {
    /// Assembles a Vtable for |Driver| by asking, slot by slot, whether the driver defines the
    /// matching method, so a driver lists only what it supports. Detection is in two steps: does a
    /// member of that name exist, then a static_assert that it has the right signature, so a method
    /// whose return type drifted is an error and not a silent null slot. The methods must be
    /// public, since this is not a friend of the driver, and none of these names may be overloaded,
    /// since `&Driver::name` has to name exactly one function.
    template <typename Driver, auto Member>
    consteval auto clkevt_vtable() -> ClockEventDevice::Vtable {
        using Vtable = ClockEventDevice::Vtable;
        using Packer = typename Vtable::template Packer<Member>;
        using Device = ClockEventDevice;

        static_assert(
            requires { &Driver::set_next_event_tick; } ||
                requires { &Driver::set_next_event_time; },
            "a clock event device must define set_next_event_tick or "
            "set_next_event_time; without one it can never be armed");

        Vtable vtable{};

        if constexpr (requires { &Driver::set_next_event_tick; }) {
            static_assert(
                requires(Driver *driver, Ticks ticks) {
                    { driver->set_next_event_tick(ticks) } -> std::same_as<Status>;
                }, "set_next_event_tick must be `auto set_next_event_tick(Ticks) -> Status`");
            vtable.set_next_event_tick = Packer::template pack<&Driver::set_next_event_tick>();
        }

        if constexpr (requires { &Driver::set_next_event_time; }) {
            static_assert(
                requires(Driver *driver, TimePoint<> deadline) {
                    { driver->set_next_event_time(deadline) } -> std::same_as<Status>;
                }, "set_next_event_time must be `auto set_next_event_time(TimePoint<>) -> Status`");
            vtable.set_next_event_time = Packer::template pack<&Driver::set_next_event_time>();
        }

        if constexpr (requires { &Driver::set_mode_periodic; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->set_mode_periodic() } -> std::same_as<Status>;
                }, "set_mode_periodic must be `auto set_mode_periodic() -> Status`");
            vtable.set_mode_periodic = Packer::template pack<&Driver::set_mode_periodic>();
        }

        if constexpr (requires { &Driver::set_mode_oneshot; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->set_mode_oneshot() } -> std::same_as<Status>;
                }, "set_mode_oneshot must be `auto set_mode_oneshot() -> Status`");
            vtable.set_mode_oneshot = Packer::template pack<&Driver::set_mode_oneshot>();
        }

        if constexpr (requires { &Driver::stop_oneshot; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->stop_oneshot() } -> std::same_as<Status>;
                }, "stop_oneshot must be `auto stop_oneshot() -> Status`");
            vtable.stop_oneshot = Packer::template pack<&Driver::stop_oneshot>();
        }

        if constexpr (requires { &Driver::resume; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->resume() } -> std::same_as<Status>;
                }, "resume must be `auto resume() -> Status`");
            vtable.resume = Packer::template pack<&Driver::resume>();
        }

        if constexpr (requires { &Driver::suspend; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->suspend() } -> std::same_as<Status>;
                }, "suspend must be `auto suspend() -> Status`");
            vtable.suspend = Packer::template pack<&Driver::suspend>();
        }

        if constexpr (requires { &Driver::shutdown; }) {
            static_assert(
                requires(Driver *driver) {
                    { driver->shutdown() } -> std::same_as<void>;
                }, "shutdown must be `auto shutdown() -> void`");
            vtable.shutdown = Packer::template pack<&Driver::shutdown>();
        }

        if constexpr (requires { &Driver::broadcast; }) {
            static_assert(
                requires(Driver *driver, CpuMask const &targets) {
                    { driver->broadcast(targets) } -> std::same_as<void>;
                }, "broadcast must be `auto broadcast(CpuMask const &) -> void`");
            vtable.broadcast = Packer::template pack<&Driver::broadcast>();
        }

        static_cast<void>(sizeof(Device));
        return vtable;
    }
} // namespace priv

/// The operations table for |Driver|, assembled from whichever of the operations that driver
/// defines. |Member| is the pointer to Driver's ClockEventDevice member, which is how a call gets
/// from the device back to its driver. A driver names itself and that member once, and writes no
/// table:
///
///     class HpetChannel {
///         ClockEventDevice m_clkevt;
///       public:
///         HpetChannel()
///             : m_clkevt("HPET", &CLKEVT_VTABLE_OF<Self, &Self::m_clkevt>, ...) {}
///
///         auto set_next_event_tick(Ticks) -> Status;
///         auto set_mode_periodic() -> Status;
///         auto shutdown() -> void;
///         // An operation the driver does not define is one it does not support.
///     };
///
/// It is a free variable template because Vtable is still incomplete inside ClockEventDevice, where
/// a static member could not be `constexpr`.
template <typename Driver, auto Member>
inline constexpr ClockEventDevice::Vtable CLKEVT_VTABLE_OF = priv::clkevt_vtable<Driver, Member>();

} // namespace ours::time

#endif // #ifndef OURS_TIME_CLOCK_EVENT_DEVICE_HPP