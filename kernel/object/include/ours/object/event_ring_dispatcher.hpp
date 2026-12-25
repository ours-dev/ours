/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_EVENT_RING_DISPATCHER_HPP
#define OURS_OBJECT_EVENT_RING_DISPATCHER_HPP 1

#include <ours/mm/vm_object.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <ustl/rc.hpp>

namespace ours::object {
/// Rights a freshly created event-ring handle carries. Read grants receiving and entering the ring;
/// Write is attenuated onto endpoint handles minted from it; Mint and Destroy derive badged
/// endpoint handles and allow revoking them.
constexpr auto RIGHTS_DEFAULT_EVENT_RING =
    Rights::Basic | Rights::Read | Rights::Write | Rights::Mint | Rights::Destroy;

class EventRingDispatcher;
using EventRingDispatcherBase = SoloDispatcher<EventRingDispatcher, RIGHTS_DEFAULT_EVENT_RING>;

/// The receiving end of a shared-memory event ring.
///
/// The ring holds a reference to its built-in EndpointDispatcher and its pinned backing VmObject,
/// and invokes its opaque teardown hook when its last user handle closes so that senders holding
/// minted endpoint handles never keep a dead receiver alive. Minting from a ring handle yields a
/// handle to its endpoint, while duplicating a ring handle keeps the receiving end.
class EventRingDispatcher final: public EventRingDispatcherBase {
    using Base = EventRingDispatcherBase;
    using Self = EventRingDispatcher;

  public:
    static constexpr auto TYPE_TAG = type_tag(ObjectType::EventRing);
    using TeardownFn = auto (*)(void *context, u64 ring_id) -> void;

    [[nodiscard]]
    static auto create(u64 ring_id, ustl::Arc<EndpointDispatcher> endpoint,
                       ustl::Arc<mm::VmObject> vmo, TeardownFn teardown, void *context,
                       KernelHandle<EventRingDispatcher> *out, Rights *rights) -> Status;

    /// The opaque broker identifier for this ring's runtime slot.
    [[nodiscard]]
    auto ring_id() const -> u64 {
        return m_ring_id;
    }

    /// The built-in endpoint attached to this ring, yielded by mint_target().
    [[nodiscard]]
    auto endpoint() const -> ustl::Arc<EndpointDispatcher> const & {
        return m_endpoint;
    }

    /// The pinned shared VmObject backing this ring's SQ/CQ pages.
    [[nodiscard]]
    auto vmo() const -> ustl::Arc<mm::VmObject> const & {
        return m_vmo;
    }

    [[nodiscard]]
    auto related_koid() const -> KoId override {
        return m_endpoint ? m_endpoint->koid() : 0;
    }

    [[nodiscard]]
    auto mint_target() -> ustl::Arc<Dispatcher> override {
        return m_endpoint;
    }

    auto on_zero_handles() -> void override;

  private:
    EventRingDispatcher(u64 ring_id, ustl::Arc<EndpointDispatcher> endpoint,
                        ustl::Arc<mm::VmObject> vmo, TeardownFn teardown, void *context);
    ~EventRingDispatcher() override;

    auto teardown_once() -> void;

    u64 const m_ring_id;
    ustl::Arc<EndpointDispatcher> const m_endpoint;
    ustl::Arc<mm::VmObject> const m_vmo;
    TeardownFn const m_teardown;
    void *const m_context;
    std::atomic<bool> m_torn_down{false};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_EVENT_RING_DISPATCHER_HPP
