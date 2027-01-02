/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/pager_dispatcher.hpp>
#include <ours/object/pager_proxy.hpp>
#include <ours/time/timer.hpp>

#include <atomic>

#include <heap/new.hpp>
#include <logz4/log.hpp>

namespace ours::object {
namespace {
    std::atomic<usize> NR_ALIVE{0};
} // namespace

PagerProxy::PagerProxy(ustl::Arc<PortDispatcher> port, u64 const key, u64 const owner_id,
                       Overtime const overtime,
                       ustl::Weak<PagerDispatcher, ustl::sync::ThreadSafePolicy> pager)
    : m_port(std::move(port))
    , m_key(key)
    , m_owner_id(owner_id)
    , m_overtime(overtime)
    , m_pager(std::move(pager)) {
    m_packet.origin = QueuedPacket::Origin::Kernel;
    m_packet.owner = this;
    NR_ALIVE.fetch_add(1, std::memory_order_relaxed);
}

/// The cycle is made last, once both halves exist: the source holds the
/// proxy from its construction, and the proxy the source from here.
auto PagerProxy::create(ustl::Arc<PortDispatcher> port, u64 const key, u64 const owner_id,
                        Overtime const overtime,
                        ustl::Weak<PagerDispatcher, ustl::sync::ThreadSafePolicy> pager,
                        ustl::Arc<PagerProxy> *const proxy_out,
                        ustl::Arc<mm::PageSource> *const source_out) -> Status {
    auto proxy = ustl::Arc<Self>::adopt(
        new (mm::ALLOC_KERNEL) Self(std::move(port), key, owner_id, overtime, std::move(pager)));
    if (!proxy) {
        return Status::NoMemory;
    }
    ustl::Arc<mm::PageSource> source;
    if (auto const status = mm::PageSource::create(ustl::Arc<mm::PageProvider>(proxy), &source);
        Status::Ok != status) {
        return status;
    }
    // Without m_lock, which comes before the pager's list lock this may be
    // called under: no other thread can reach the proxy until the source is
    // handed out, so there is nothing to exclude.
    [&]() TA_NO_THREAD_SAFETY_ANALYSIS { proxy->m_source = source; }();
    *proxy_out = std::move(proxy);
    *source_out = std::move(source);
    return Status::Ok;
}

/// By the time the last reference goes, the port has nothing of this
/// proxy's: the cycle is cut only once the packet is back for good.
PagerProxy::~PagerProxy() {
    DEBUG_ASSERT(!(m_flags & Flags::PacketOut),
                 "a pager proxy destroyed with its packet on the port");
    DEBUG_ASSERT(!(m_flags & Flags::CompletePending),
                 "a pager proxy destroyed with its Complete pending");
    DEBUG_ASSERT(m_pending.empty(), "a pager proxy destroyed with requests to send");
    DEBUG_ASSERT(!m_pager_hook.is_linked(), "a pager proxy destroyed on its pager's list");
    NR_ALIVE.fetch_sub(1, std::memory_order_relaxed);
}

auto PagerProxy::announce() -> void {
    Guard guard{m_lock};
    m_flags |= Flags::Announced;
}

auto PagerProxy::nr_alive() -> usize {
    return NR_ALIVE.load(std::memory_order_relaxed);
}

auto PagerProxy::send_async_request(mm::PageRequest *const request) -> void {
    Guard guard{m_lock};
    DEBUG_ASSERT(!(m_flags & Flags::SourceClosed), "a closed source sends nothing");
    send_locked(request);
}

/// The request is the one the packet carries, or one waiting for it, or one
/// the packet carried into a port that had lost its handles and was never
/// read; only the first two are this proxy's to let go of.
auto PagerProxy::clear_async_request(mm::PageRequest *const request) -> void {
    Guard guard{m_lock};
    if (request == m_active) {
        m_active = nullptr;
        // Back from the port if it is still queued. If it is not, the port
        // has handed it out or dropped it and is about to call free(), which
        // finds no request on it.
        if (m_port->cancel_queued(&m_packet)) {
            m_flags &= ~Flags::PacketOut;
            on_packet_back_locked();
        }
        return;
    }
    if (is_queued(*request)) {
        m_pending.erase(*request);
    }
}

/// |old| is in one of the places clear_async_request() looks:
///
///   - the packet carries it: |heir| asks for the same range, so the packet
///     stays on the port as it is, and only who it answers for changes;
///   - it waits for the packet: |heir| takes its place in that line;
///   - neither: the pager has read the packet and is answering the range,
///     and its supply completes |heir| too, so nothing is sent. (Or the port
///     lost its last handle; then nothing would be read anyway.)
auto PagerProxy::swap_async_request(mm::PageRequest *const old, mm::PageRequest *const heir)
    -> void {
    Guard guard{m_lock};
    DEBUG_ASSERT(!(m_flags & Flags::SourceClosed), "a closed source hands nothing on");
    if (old == m_active) {
        m_active = heir;
        return;
    }
    if (is_queued(*old)) {
        auto _ = m_pending.insert(m_pending.iterator_to(*old), *heir);
        m_pending.erase(*old);
    }
}

/// Waits in rounds of warn_every, saying so in the log after each, and gives
/// up with TimeOut once give_up_after has passed: a pager that never answers
/// fails the faulting thread's access instead of holding it for ever. A
/// suspend does not end a wait that may not be interrupted by one; a kill
/// always does.
auto PagerProxy::wait_on_event(sync::Event *const event, task::Interruptible const interruptible)
    -> Status {
    auto ignored = task::ThreadSignals::Suspend;
    if (interruptible == task::Interruptible::Yes) {
        ignored = task::ThreadSignals::None;
    }
    auto waited = Duration(0);
    for (;;) {
        auto const status = event->wait(
            time::Deadline::at(time::SteadyClock::now() + m_overtime.warn_every), ignored);
        if (Status::TimeOut != status) {
            return status;
        }
        waited += m_overtime.warn_every;
        auto const waited_ms = duration_cast<Milliseconds>(waited).count();
        if (waited >= m_overtime.give_up_after) {
            log::warn("pager: a page request on key {:#x} waited {} ms unanswered; it times out",
                      m_key, waited_ms);
            return Status::TimeOut;
        }
        log::warn("pager: a page request on key {:#x} has waited {} ms", m_key, waited_ms);
    }
}

/// The source sends nothing after this: its requests are all completed. The
/// Complete packet is the last one, sent after whatever is still out.
auto PagerProxy::on_detach() -> void {
    Guard guard{m_lock};
    DEBUG_ASSERT(!(m_flags & Flags::SourceClosed));
    if (!(m_flags & Flags::Announced)) {
        return;
    }
    m_flags |= Flags::CompletePending;
    send_locked(&m_complete);
}

/// The source is done with this proxy. If the port can still have the
/// packet -- the Complete is queued or waiting to be -- the cycle stays, and
/// free() of the Complete cuts it.
auto PagerProxy::on_close() -> void {
    // Dropped after the guard: declared before it.
    Cut cut;
    Guard guard{m_lock};
    m_flags |= Flags::SourceClosed;
    cut = cut_if_done_locked();
}

/// The port is done with the packet: a pager read it, or the port dropped it
/// as it lost its last handle. Either way it is this proxy's again.
auto PagerProxy::free(QueuedPacket *const packet) -> void {
    // Dropped after the guard: declared before it. It may hold the last
    // reference to the source, whose destructor takes the source's lock and
    // drops the last reference to this proxy; nothing here touches the
    // proxy once the guard is gone.
    Cut cut;
    Guard guard{m_lock};
    DEBUG_ASSERT(packet == &m_packet && !!(m_flags & Flags::PacketOut),
                 "the port handed back a packet not out");
    m_flags &= ~Flags::PacketOut;

    if (m_active == &m_complete) {
        m_active = nullptr;
        m_flags &= ~Flags::CompletePending;
        DEBUG_ASSERT(m_pending.empty(), "a request after the Complete packet");
    } else {
        m_active = nullptr;
        on_packet_back_locked();
    }
    cut = cut_if_done_locked();
}

/// The source's close() calls on_detach() and on_close() here, which take
/// m_lock, so it runs with m_lock let go, through a reference that keeps the
/// source alive across it.
auto PagerProxy::on_pager_close() -> void {
    ustl::Arc<mm::PageSource> source;
    {
        Guard guard{m_lock};
        m_flags |= Flags::PagerClosed;
        m_pager = {};
        if (!(m_flags & Flags::SourceClosed)) {
            source = m_source;
        }
    }
    if (source) {
        source->close();
    }

    // Dropped after the guard: declared before it.
    Cut cut;
    Guard guard{m_lock};
    // Nobody reads the port for this pager any more. A Complete waiting
    // behind the packet is dropped first, so that taking the packet back
    // below does not send it.
    if (!!(m_flags & Flags::CompletePending) && is_queued(m_complete)) {
        m_pending.erase(m_complete);
        m_flags &= ~Flags::CompletePending;
    }
    // Whatever the packet carries, a Complete or a Read the source has taken
    // back, comes off the port if it is still queued. If it is not, free() is
    // coming, and cuts the cycle there.
    if (!!(m_flags & Flags::PacketOut) && m_port->cancel_queued(&m_packet)) {
        m_flags &= ~Flags::PacketOut;
        if (m_active == &m_complete) {
            m_flags &= ~Flags::CompletePending;
        }
        m_active = nullptr;
    }
    cut = cut_if_done_locked();
}

auto PagerProxy::send_locked(mm::PageRequest *const request) -> void {
    // A pager that has closed reads nothing more: its Complete would only
    // keep the cycle waiting for a reader that will never come.
    if (request == &m_complete && !!(m_flags & Flags::PagerClosed)) {
        m_flags &= ~Flags::CompletePending;
        return;
    }
    if (!!(m_flags & Flags::PacketOut)) {
        m_pending.push_back(*request);
        return;
    }

    auto &packet = m_packet.packet;
    packet = PortPacket{};
    packet.key = m_key;
    packet.type = PacketType::PageRequest;
    packet.status = Status::Ok;
    if (request == &m_complete) {
        packet.page_request.command = PageRequestCommand::Complete;
    } else {
        packet.page_request.command = PageRequestCommand::Read;
        packet.page_request.offset = offset(*request);
        packet.page_request.length = len(*request);
    }

    auto status = Status::BadHandle;
    if (!(m_flags & Flags::PortGone)) {
        status = m_port->queue(&m_packet);
    }
    if (Status::Ok == status) {
        m_flags |= Flags::PacketOut;
        m_active = request;
        return;
    }

    // The port has lost its last handle, and nothing sent to it is ever read
    // or handed back. The packet stays this proxy's. A Read is left to its
    // waiter, whose wait ends by overtime or by the detach that comes when
    // the VMO goes; a Complete is as good as delivered, or the cycle would
    // wait for a free() that never comes.
    DEBUG_ASSERT(Status::BadHandle == status);
    m_flags |= Flags::PortGone;
    if (request == &m_complete) {
        m_flags &= ~Flags::CompletePending;
    }
}

/// A loop, because a send into a port that has lost its handles leaves the
/// packet here: then the next request goes the same way, and the queue
/// drains.
auto PagerProxy::on_packet_back_locked() -> void {
    while (!(m_flags & Flags::PacketOut)) {
        auto front = m_pending.front();
        if (!front) {
            return;
        }
        auto &request = *front;
        m_pending.pop_front();
        send_locked(&request);
    }
}

/// The pager lets go of this proxy here too, under m_lock, which comes
/// before its list lock: a proxy whose cycle is cut has nothing left for the
/// pager to close.
auto PagerProxy::cut_if_done_locked() -> Cut {
    if (!(m_flags & Flags::SourceClosed) ||
        !!(m_flags & (Flags::CompletePending | Flags::PacketOut)) || !m_source) {
        return {};
    }
    Cut cut;
    cut.source = std::move(m_source);
    // Empty when the pager has gone, which took this proxy off its list first.
    cut.pager = m_pager.lock();
    if (cut.pager) {
        cut.pager_ref = cut.pager->release_proxy(this);
    }
    m_pager = {};
    return cut;
}
} // namespace ours::object
