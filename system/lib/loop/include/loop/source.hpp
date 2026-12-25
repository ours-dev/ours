/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LOOP_SOURCE_HPP
#define LOOP_SOURCE_HPP 1

#include <array>
#include <new>
#include <type_traits>

#include <ours/port.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>
#include <ustl/dyn.hpp>
#include <ustl/option.hpp>

namespace loop {
namespace dispatch {
    USTL_DYN_MEMBER(Arm, arm);
    USTL_DYN_MEMBER(Rearm, rearm);
    USTL_DYN_MEMBER(Accept, accept);
    USTL_DYN_MEMBER(Disarm, disarm);
} // namespace dispatch

/// What the Loop asks of anything it delivers from, and all it knows of it:
///   - arm(port, key): from now on its packets reach |port| under |key|;
///   - rearm(port, key): one packet was handled, let the next one come;
///   - accept(packet): what the Waiter is told, none for a packet that is not this kind's;
///   - disarm(port): let go of it, and close its handle.
using Source = ustl::Dyn<
    ustl::Method<dispatch::Arm, auto(ours::Uandle, u64)->ours::Status>,
    ustl::Method<dispatch::Rearm, auto(ours::Uandle, u64)->ours::Status>,
    ustl::Method<dispatch::Accept, auto(ours::PortPacket const &)->ustl::Option<ours::Signals>>,
    ustl::Method<dispatch::Disarm, auto(ours::Uandle)->void>>;

template <typename S>
concept EventSource = Source::MODELED_BY<S>;

/// A source held by value, or none. It is trivially destructible, so that a table of them needs no
/// destructor, and so is every source it takes: one is dropped without being destroyed.
class InlineSource final {
  public:
    /// The most a source may take, and its alignment.
    static constexpr auto SIZE = usize{8};
    static constexpr auto ALIGN = usize{4};

    constexpr InlineSource() = default;

    // The reference points into the storage, so a copy would share the original's source.
    InlineSource(InlineSource const &) = delete;
    auto operator=(InlineSource const &) -> InlineSource & = delete;

    template <EventSource S>
    auto emplace(S const &source) -> void {
        static_assert(sizeof(S) <= SIZE && alignof(S) <= ALIGN, "the source does not fit");
        static_assert(std::is_trivially_destructible_v<S>,
                      "a source is dropped without being destroyed");
        m_source = ustl::Ref<Source>{*::new (static_cast<void *>(m_storage.data())) S(source)};
    }

    auto reset() -> void {
        m_source = ustl::Ref<Source>{};
    }

    /// Whether a source is held.
    explicit operator bool() const {
        return static_cast<bool>(m_source);
    }

    /// Calls a method of the source held; with none held, the call traps.
    auto operator->() const {
        return m_source.operator->();
    }

  private:
    alignas(ALIGN) std::array<std::byte, SIZE> m_storage{};
    ustl::Ref<Source> m_source{};
};

/// A handle's signals: a one-shot wait, armed again for each packet.
class WaitSource final {
  public:
    WaitSource(ours::Uandle const handle, ours::Signals const signals)
        : m_handle{handle}, m_signals{signals} {}

    [[nodiscard]]
    auto arm(ours::Uandle const port, u64 const key) -> ours::Status {
        return ours::object_wait_async(m_handle, port, key, m_signals,
                                       ours::WaitAsyncOptions::None);
    }

    [[nodiscard]]
    auto rearm(ours::Uandle const port, u64 const key) -> ours::Status {
        return arm(port, key);
    }

    [[nodiscard]]
    auto accept(ours::PortPacket const &packet) -> ustl::Option<ours::Signals> {
        if (packet.type != ours::PacketType::SignalOne) {
            return ustl::NONE;
        }
        return ustl::some(packet.signal.observed);
    }

    auto disarm(ours::Uandle /*port*/) -> void {
        // The Loop owns the handle, so the close cannot be refused. It ends the wait.
        auto _ = ours::uandle_close(m_handle);
    }

  private:
    ours::Uandle m_handle;
    ours::Signals m_signals;
};
} // namespace loop

#endif // #ifndef LOOP_SOURCE_HPP
