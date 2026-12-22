/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// pc-ps2: the PS/2 keyboard driver, a component of dev's root. It reads the keyboard from user
/// space over a shared-memory EventRing and an exclusive interrupt source handle: the kernel only hands
/// it the interrupt line and the I/O ports, and knows nothing of keys.
///
/// The objects:
///   - the roots of the interrupt lines and of the I/O ports, which the root hands out
///     through its built-ins ours.resource.Irq and ours.resource.Ioport, reached
///     through this component's /svc because root.cm offers it both;
///   - the ACPI route service, ours.acpi.Route, which root.cm offers it too: the
///     keyboard is ISA IRQ 1 to this driver, and the service says which global system
///     interrupt (GSI) that is on this machine, from the firmware's tables. The kernel
///     is given that GSI and never the ISA number;
///   - the i8042's two ports, 0x60 and 0x64, opened to this process with
///     ioports_request (i8042.hpp);
///   - a physical interrupt source handle on the keyboard's line, whose number interrupt_map
///     gives for that GSI, created in the default mode via event_source_create so the line is
///     claimed exclusively while masked, unmasked on HwTokenOp::Bind, and coalesced
///     losslessly under reserved-credit Oneshot flow control;
///   - a shared-memory EventRing the interrupt source is bound to, on which the one thread
///     batches HwTokenOp::Ack and waits in a single ring_enter call;
///   - the decoder, which turns the bytes into keys (keymap.hpp).
///
/// The events, for one key:
///   1. the keyboard sends its scancode; the controller holds it in its output
///      buffer and raises its line (ISA 1);
///   2. the kernel's Oneshot IRQ handler posts an IrqFired completion onto the
///      EventRing's reserved slot and wakes this thread in ring_enter;
///   3. the driver reads the data port while the status says a byte waits, and logs
///      each key pressed, as `pc-ps2: key a`;
///   4. the next ring_enter submits HwTokenOp::Ack and waits in one fused trap. Any
///      edge that arrived after the last port read was coalesced by the kernel and
///      delivers an immediate IrqFired completion without blocking.
///
/// Before it says `pc-ps2: ready` it checks what hands the line back when a driver dies: while an
/// interrupt source handle holds the line, a second event_source_create answers AlreadyBound, and once the holder is
/// closed (as every handle of a dying process is), event_source_create takes the line again. A
/// check that fails says so with FAILED in the line, which fails ours-verify's boot check.
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/process_args.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>
#include <ours/vma.hpp>

#include <array>
#include <span>
#include <string_view>
#include <utility>

#include "i8042.hpp"
#include "keymap.hpp"
#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring/ring_buffer.hpp>
#include <fsio/fsio.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>
#include <prot/acpi.hpp>
#include <prot/acpi_client.hpp>
#include <prot/resource.hpp>
#include <prot/resource_client.hpp>
#include <ustl/result.hpp>
#include <wire/wire.hpp>

namespace {
using ours::Status;
using ours::Uandle;

/// The keyboard's ISA IRQ, the one number a PC's keyboard is known by. Only
/// the route service is asked what it means on this machine; the kernel is
/// never given it.
constexpr auto ISA_KEYBOARD = u32{1};

/// The vector badge its HwToken's IrqFired completions carry.
constexpr auto KEYBOARD_KEY = u64{1};

/// Says on the debug console that |what| answered |status|.
auto report(std::string_view const what, Status const status) -> void {
    auto _ = ort::debug_line({"pc-ps2: ", what, ": ", ours::to_string(status)});
}

/// Says that the check |what| answered |got| where |expected| was due, with
/// FAILED in the line.
auto fail(std::string_view const what, Status const got, Status const expected) -> void {
    auto _ = ort::debug_line({"pc-ps2: ", what, " = ", ours::to_string(got), " (expected ",
                              ours::to_string(expected), ") FAILED"});
}

/// How a line signals, as the route service says it, for the log.
auto trigger_name(prot::acpi::Trigger const trigger) -> std::string_view {
    switch (trigger) {
        case prot::acpi::Trigger::Edge:
            return "edge";
        case prot::acpi::Trigger::Level:
            return "level";
    }
    return "unknown trigger";
}

auto polarity_name(prot::acpi::Polarity const polarity) -> std::string_view {
    switch (polarity) {
        case prot::acpi::Polarity::ActiveHigh:
            return "active high";
        case prot::acpi::Polarity::ActiveLow:
            return "active low";
    }
    return "unknown polarity";
}

/// Opens the i8042's two ports to this process with |ioport|, the root of
/// the I/O ports: each port alone, since 0x61 to 0x63 between them belong
/// to other devices.
auto open_ports(Uandle const ioport) -> Status {
    for (auto const port: {pc_ps2::i8042::COMMAND_PORT, pc_ps2::i8042::DATA_PORT}) {
        if (auto const status = ours::ioports_request(ioport, port, 1); status != Status::Ok) {
            return status;
        }
    }
    return Status::Ok;
}

/// What the route service says of the keyboard's line: the GSI it arrives on,
/// which the firmware's interrupt source overrides decide and which need not
/// equal the ISA number, and how it signals. Logged in one line.
auto keyboard_route() -> ustl::Result<prot::acpi::IsaIrqReply, Status> {
    auto const route = prot::acpi::isa_irq(ISA_KEYBOARD);
    if (route.is_err()) {
        return ustl::err(route.unwrap_err());
    }
    char isa[10];
    char gsi[10];
    auto _ = ort::debug_line({"pc-ps2: ISA ", ort::decimal(ISA_KEYBOARD, isa), " is on GSI ",
                              ort::decimal(route->gsi, gsi), ", ", trigger_name(route->trigger),
                              ", ", polarity_name(route->polarity)});
    return ustl::ok(route.unwrap());
}

/// An interrupt source handle on the keyboard's physical line, which is the pin
/// |gsi| in interrupt domain |domain|, created with |irq|, the root of the
/// interrupt lines, after checking exclusive line ownership and immediate
/// release on handle_close.
auto take_line(Uandle const irq, u32 const domain, u32 const gsi) -> ustl::Result<Uandle, Status> {
    auto number = u32{0};
    if (auto const status = ours::interrupt_map(irq, domain, gsi, &number); status != Status::Ok) {
        report("interrupt_map(the keyboard's GSI)", status);
        return ustl::err(status);
    }
    constexpr auto OPTIONS = ours::InterruptOptions::ModeDefault;
    constexpr auto RIGHTS = ours::EVENT_SOURCE_DEFAULT_RIGHTS;
    auto const aux = ours::pack_irq_source_aux(number, std::to_underlying(OPTIONS));

    auto first = Uandle::Invalid;
    if (auto const status = ours::event_source_create(irq, aux, RIGHTS, &first);
        status != Status::Ok) {
        return ustl::err(status);
    }
    auto second = Uandle::Invalid;
    if (auto const status = ours::event_source_create(irq, aux, RIGHTS, &second);
        status != Status::AlreadyBound) {
        fail("event_source_create(ISA 1, held)", status, Status::AlreadyBound);
        if (status == Status::Ok) {
            auto _ = ours::handle_close(second);
        }
    }
    if (auto const status = ours::handle_close(first); status != Status::Ok) {
        return ustl::err(status);
    }
    auto line = Uandle::Invalid;
    if (auto const status = ours::event_source_create(irq, aux, RIGHTS, &line);
        status != Status::Ok) {
        fail("event_source_create(ISA 1, after its holder closed)", status, Status::Ok);
        return ustl::err(status);
    }
    return ustl::ok(line);
}

/// Takes every byte the controller holds, and logs the keys they press.
auto read_keys(pc_ps2::Decoder &decoder) -> void {
    for (auto byte = pc_ps2::i8042::read_byte(); byte.is_some();
         byte = pc_ps2::i8042::read_byte()) {
        if (auto const key = decoder.feed(*byte); key.is_some()) {
            auto _ = ort::debug_line({"pc-ps2: key ", key->name()});
        }
    }
}

/// Waits on |ring| for |irq_source|'s IrqFired completions, drains the keyboard
/// controller on each, and fuses HwTokenOp::Ack into the next ring_enter wait.
auto serve(event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> &ring, Uandle const irq_source,
           pc_ps2::Decoder &decoder) -> Status {
    u32 pending_submit = 0;
    for (;;) {
        u32 submitted = 0;
        u32 ready = 0;
        if (auto const status =
                ours::ring_enter(ring.handle(), pending_submit, ours::RingEnterOptions::Wait,
                                 ours::INSTANT_INFINITE, &submitted, &ready);
            status != Status::Ok) {
            report("ring_enter", status);
            return status;
        }
        if (pending_submit != 0 && submitted != pending_submit) {
            report("ring_enter(HwTokenOp::Ack)", Status::BadState);
            return Status::BadState;
        }
        pending_submit = 0;

        bool fired = false;
        auto const drained =
            ring.drain_cq(ours::EVENT_RING_CAPACITY, [&](event_ring::CompletionEntry const &cqe) {
                if (cqe.kind == event_ring::CompletionKind::IrqFired &&
                    cqe.sender_badge == KEYBOARD_KEY) {
                    fired = true;
                }
            });
        if (!drained.has_value()) {
            report("drain_cq", Status::BadState);
            return Status::BadState;
        }
        if (!fired) {
            continue;
        }
        read_keys(decoder);
        if (!ring.push_sq(event_ring::SubmissionEntry::make_hw_ack(irq_source)).has_value()) {
            report("push_sq(HwTokenOp::Ack)", Status::NoSpace);
            return Status::NoSpace;
        }
        pending_submit = 1;
    }
}
} // namespace

auto main(int, char **) -> int {
    if (auto const status = fsio::install(); status != Status::Ok) {
        report("fsio::install()", status);
        return 1;
    }
    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    if (vma == Uandle::Invalid) {
        report("VmaRoot", Status::NotFound);
        return 1;
    }

    // Where the keyboard's line is comes first: a driver that cannot say
    // stops before it touches the controller, and holds no resource of the
    // root while it waits for the service.
    auto const route = keyboard_route();
    if (route.is_err()) {
        report("asking the route service for the keyboard's GSI", route.unwrap_err());
        return 1;
    }

    // The ports next, which the reset needs, then the line, which is
    // taken once the controller raises it only for keys.
    auto const ioport = prot::resource::get(prot::resource::IOPORT_PROTOCOL);
    if (ioport.is_err()) {
        report("getting the I/O port resource", ioport.unwrap_err());
        return 1;
    }
    if (auto const status = open_ports(ioport.unwrap()); status != Status::Ok) {
        report("ioports_request", status);
        return 1;
    }
    auto _ = ours::handle_close(ioport.unwrap());

    if (auto const status = pc_ps2::i8042::reset(); status != Status::Ok) {
        report("resetting the keyboard controller", status);
        return 1;
    }

    auto const irq = prot::resource::get(prot::resource::IRQ_PROTOCOL);
    if (irq.is_err()) {
        report("getting the IRQ resource", irq.unwrap_err());
        return 1;
    }
    auto const irq_source = take_line(irq.unwrap(), route->domain, route->gsi);
    // The interrupt source handle holds the physical line for as long as it lives,
    // without the resource.
    auto _ = ours::handle_close(irq.unwrap());
    if (irq_source.is_err()) {
        report("taking the keyboard's line", irq_source.unwrap_err());
        return 1;
    }

    auto ring_handle = Uandle::Invalid;
    auto ring_vmo = Uandle::Invalid;
    if (auto const status =
            ours::ring_create(ours::RingCreateOptions::None, &ring_handle, &ring_vmo);
        status != Status::Ok) {
        report("ring_create", status);
        return 1;
    }
    ours::VirtAddr ring_addr{};
    auto const map_status =
        ours::vma_map(vma, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0, ring_vmo, 0,
                      ours::EVENT_RING_VMO_BYTES, &ring_addr);
    auto _ = ours::handle_close(ring_vmo);
    if (map_status != Status::Ok) {
        report("vma_map(EventRing)", map_status);
        return 1;
    }
    auto *const page = reinterpret_cast<event_ring::SharedRingPage<ours::EVENT_RING_CAPACITY> *>(
        std::to_underlying(ring_addr));
    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> ring{*page, ring_handle};
    if (!ring.push_sq(event_ring::SubmissionEntry::make_hw_bind(irq_source.unwrap(), ring.handle(),
                                                                KEYBOARD_KEY))
             .has_value()) {
        report("push_sq(HwTokenOp::Bind)", Status::NoSpace);
        return 1;
    }
    u32 submitted = 0;
    u32 ready = 0;
    if (auto const status =
            ours::ring_enter(ring_handle, 1, ours::RingEnterOptions::None, &submitted, &ready);
        status != Status::Ok || submitted != 1) {
        report("ring_enter(HwTokenOp::Bind)", status != Status::Ok ? status : Status::BadState);
        return 1;
    }

    // Drain any scancodes buffered before the line was bound so the controller
    // can raise a fresh edge on the next keystroke.
    pc_ps2::Decoder decoder;
    read_keys(decoder);
    auto _ = ort::debug_line("pc-ps2: ready");

    auto _ = serve(ring, irq_source.unwrap(), decoder);
    return 1;
}
