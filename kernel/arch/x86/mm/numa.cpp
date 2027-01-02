#include <ours/init.hpp>
#include <ours/platform/acpi.hpp>
#include <ours/start.hpp>

#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>

namespace ours {
// This translation unit is built only when a NUMA mode is selected (kernel/arch/x86/mm/BUILD.gn
// gates it on mm_numa || mm_numa_emulation), so the macros from //kernel/products:memory are always
// defined here; the copy keeps the gate readable.
static bool const NUMA_ENABLED = MM_NUMA || MM_NUMA_EMULATION;

WEAK_LINK
auto pci_init_numa() -> Status {
    return Status::Unsupported;
}

WEAK_LINK
auto acpi_init_numa() -> Status {
    return Status::Unsupported;
}

INIT_CODE
static auto x86_init_numa() -> void {
    if (!NUMA_ENABLED) {
        return;
    }

    auto const from_acpi = acpi_init_numa();
    if (Status::Ok == from_acpi) {
        return;
    }

    auto const from_pci = pci_init_numa();
    if (Status::Ok == from_pci) {
        return;
    }

    // Neither source gave a topology. Both statuses are named because the two fail for unrelated
    // reasons and the interesting one is whichever was expected to work. Said out loud because the
    // boot that follows is otherwise indistinguishable from a healthy one: PmNode::bootstrap()
    // fails only when no node owns memory at all, so whatever node set it does find goes through
    // create_nodes(), init() and connect_nodes() and dumps an ordinary fallback order, and "this
    // machine declares no NUMA" and "the topology parse failed" would print the same nothing.
    //
    // This does not say how many nodes come up, because it cannot know: acpi_init_numa() applies
    // the SRAT's memory affinities region by region, marking every domain it moves as a possible
    // node, and nothing rolls those marks back, so a walk that stops half way (bootmem refusing one
    // range) arrives here with part of the machine's nodes already registered. The node count is
    // reported by PmNode::bootstrap(), where it is a fact.
    //
    // A missing or unreadable SLIT is a topology without distances, not the absence of a topology:
    // acpi_init_numa() finishes the discovery and returns Ok for it. See docs/changes/261029/mm.md.
    log::info("numa: no firmware topology (acpi {}, pci {})", to_string(from_acpi),
              to_string(from_pci));
}

/// Gathers NUMA topology before the PMM initializes, when the architecture supports it. A hook
/// keeps `init_platform_early` free of the preprocessor macros that would enable or disable NUMA
/// there.
GKTL_INIT_HOOK(NumaInit, x86_init_numa, gktl::InitLevel::Numa);

} // namespace ours