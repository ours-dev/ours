#include <ours/arch/apic.hpp>
#include <ours/assert.hpp>

#include <ustl/views/span.hpp>

namespace ours {
auto apic_send_ipi_self(arch::IrqVec vector, ApicDeliveryMode mode) -> void {
    arch::IpiRequest request{};
    request.set_vector(u32(vector));
    request.set_dest_mode(arch::ApicDestinationMode::Physical);
    request.set_level(arch::ApicIpiLevel::Assert);
    request.set_delivery_mode(mode);
    XAPIC->send_ipi_self(request);
}

namespace {
    /// Everything about an IPI except who it is for: a multicast differs from a unicast in exactly
    /// one field (physical destination mode names one APIC per send), so the rest of the request is
    /// the same word for every target.
    auto make_ipi_request(arch::IrqVec vector, ApicDeliveryMode mode) -> arch::IpiRequest {
        arch::IpiRequest request{};
        request.set_vector(u32(vector));
        request.set_target(arch::ApicIpiTarget::TheOne);
        request.set_dest_mode(arch::ApicDestinationMode::Physical);
        request.set_level(arch::ApicIpiLevel::Assert);
        request.set_delivery_mode(mode);
        return request;
    }
} // namespace

auto apic_send_ipi_unicast(CpuNum target, arch::IrqVec vector, ApicDeliveryMode mode) -> void {
    DEBUG_ASSERT(apic_can_reach(target));
    auto request = make_ipi_request(vector, mode);
    request.set_dest(apic_id_of(target));
    XAPIC->send_ipi(request);
}

auto apic_try_send_ipi_unicast(CpuNum target, arch::IrqVec vector, ApicDeliveryMode mode)
    -> bool {
    if (!apic_can_reach(target)) {
        return false;
    }
    auto request = make_ipi_request(vector, mode);
    request.set_dest(apic_id_of(target));
    return XAPIC->try_send_ipi(request);
}

auto apic_send_ipi_multicast(CpuMask const &targets, arch::IrqVec vector, ApicDeliveryMode mode)
    -> void {
    // The CPU-to-APIC translation happens here, because this layer knows the mapping, and it keeps
    // the interrupt-disabled window below to nothing but register writes.
    u32 dests[MAX_CPU];
    auto count = usize{0};
    targets.for_each([&dests, &count](CpuNum cpunum) {
        DEBUG_ASSERT(apic_can_reach(cpunum));
        if (!apic_can_reach(cpunum)) {
            return;
        }
        dests[count++] = apic_id_of(cpunum);
    });

    if (count == 0) {
        return;
    }

    XAPIC->send_ipi_multicast(make_ipi_request(vector, mode),
                              ustl::views::Span<u32 const>(dests, count));
}

auto apic_send_ipi_broadcast(arch::IrqVec vector, ApicDeliveryMode mode) -> void {
    arch::IpiRequest request{};
    request.set_vector(u32(vector));
    request.set_dest_mode(arch::ApicDestinationMode::Physical);
    request.set_level(arch::ApicIpiLevel::Assert);
    request.set_delivery_mode(mode);
    XAPIC->broadcast_ipi(request);
}

} // namespace ours
