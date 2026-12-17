/// Copyright 2026 The Ours Authors
///
/// Use of this source code is governed by a MIT-style
/// license that can be found in the LICENSE file or at
/// https://opensource.org/licenses/MIT

#ifndef OURS_IRQ_REGISTRATION_HPP
#define OURS_IRQ_REGISTRATION_HPP

#include <ours/irq/types.hpp>

#include <atomic>

#include <ustl/collections/intrusive/list.hpp>

namespace ours::irq {
class Line;

/// One handler hung on an interrupt line: the function to call and the context it is called with.
/// The owner owns the registration (a static for a driver, embedded in an interrupt object) and
/// passes it to irq::attach(); the irq layer never allocates one.
///
/// The owner keeps it alive and at the same address until irq::detach() has returned, since the
/// line links it through `m_hook`, a SafeLink hook: destroying a still-linked registration traps,
/// and the class can be neither copied nor moved. The owner never attaches and detaches one
/// registration at the same time on two CPUs: the line's lock covers the line, not the
/// registration.
class Registration final {
    using Self = Registration;

  public:
    struct Callbacks {
        IrqHandler handle = nullptr;
        IrqRevocationHandler revoke = nullptr;
        IrqCompletionCheck ready = nullptr;
    };

    /// The callbacks share one caller-owned context. Revoke opts into domain
    /// removal; Ready is required for deferred work and is called under L1
    /// before completion may reopen the line.
    constexpr Registration(Callbacks const callbacks, void *const context,
                           RegistrationOptions const options) noexcept
        : m_callbacks(callbacks), m_context(context), m_options(options) {}

    Registration(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    [[nodiscard]]
    constexpr auto is_shared() const -> bool {
        return !!(m_options & RegistrationOptions::Shared);
    }

    /// Asks for the line for good: it takes only an empty line, and the line
    /// then refuses every other attach and refuses to let this one go.
    [[nodiscard]]
    constexpr auto is_permanent() const -> bool {
        return !!(m_options & RegistrationOptions::Permanent);
    }

    /// Asks the line to stay masked after an interrupt this registration answers
    /// WakeThread for, until irq::finalize_oneshot().
    [[nodiscard]]
    constexpr auto is_oneshot() const -> bool {
        return !!(m_options & RegistrationOptions::Oneshot);
    }

    /// The line this registration is attached to, or VIrqNum::Invalid when it is on none. An
    /// acquire load: a reader that sees Invalid after a removal also sees everything the removal
    /// did first, which lets irq::detach() answer NotFound without the line's lock.
    [[nodiscard]]
    auto line_id() const -> VIrqNum {
        return m_line.load(std::memory_order_acquire);
    }

    [[nodiscard]]
    auto is_attached() const -> bool {
        return line_id() != VIrqNum::Invalid;
    }

  private:
    // Line writes `m_line` together with linking `m_hook`, so the two cannot disagree.
    friend class Line;

    [[nodiscard]]
    auto on_event() const -> IrqReturn {
        return m_callbacks.handle(line_id(), m_context);
    }

    /// Whether the kernel may take this registration off its line.
    [[nodiscard]]
    auto is_revocable() const -> bool {
        return m_callbacks.revoke != nullptr;
    }

    /// Tells the owner the kernel is taking the registration off its line; the
    /// line calls it, with its lock held, after unlinking the registration.
    auto notify_revoked() const -> void {
        if (m_callbacks.revoke) {
            m_callbacks.revoke(line_id(), m_context);
        }
    }

    [[nodiscard]]
    constexpr auto is_valid() const -> bool {
        constexpr auto OPTIONS = RegistrationOptions::Shared | RegistrationOptions::Permanent |
                                 RegistrationOptions::Oneshot;
        if (!m_callbacks.handle || !!(m_options & ~OPTIONS)) {
            return false;
        }
        if (is_permanent() && (is_shared() || is_oneshot())) {
            return false;
        }
        if (is_oneshot() && !m_callbacks.ready) {
            return false;
        }
        return !(is_shared() && is_oneshot());
    }

    [[nodiscard]]
    auto ready_to_complete() const -> bool {
        return m_callbacks.ready != nullptr && m_callbacks.ready(m_context);
    }

    Callbacks const m_callbacks;
    void *const m_context;
    RegistrationOptions const m_options;
    /// Written under the lock of the line it names, and by a removal as the
    /// last thing it does to the registration (Line::revoke()); read without that
    /// lock by detach() to find the line.
    std::atomic<VIrqNum> m_line{VIrqNum::Invalid};
    ustl::collections::intrusive::ListMemberHook<> m_hook;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_hook, ManagedOption);
    USTL_DECLARE_LIST(Self, List, ManagedOption);
};
} // namespace ours::irq

#endif // OURS_IRQ_REGISTRATION_HPP
