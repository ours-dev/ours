/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/phys/code_patching.hpp>

#include <arch/x86/code_patches.hpp>
#include <arch/x86/processor/feature.hpp>

namespace ours::phys {
namespace {
    auto noop_permission_hook(VirtAddr, usize) -> void {}

    auto find_matching_blob(code_patching::CaseId const case_id,
                            ustl::views::Span<code_patching::CodePatchBlob const> const blobs)
        -> code_patching::CodePatchBlob const * {
        for (auto const &blob: blobs) {
            if (blob.case_id == case_id) {
                return &blob;
            }
        }
        return nullptr;
    }

    auto x86_select_alternative(code_patching::CaseId const case_id,
                                ustl::views::Span<code_patching::CodePatchBlob const> const blobs)
        -> code_patching::CodePatchBlob const * {
        arch::X86CpuFeature features;
        features.init();

        if (case_id == static_cast<code_patching::CaseId>(arch::X86CodePatchCase::MemcpyErms) ||
            case_id == static_cast<code_patching::CaseId>(arch::X86CodePatchCase::MemsetErms)) {
            if (!features.has_feature(arch::CpuFeatureType::Erms)) {
                return nullptr;
            }
            return find_matching_blob(case_id, blobs);
        }
        return nullptr;
    }
} // namespace

auto arch_apply_kernel_code_patches(
    ustl::views::Span<code_patching::CodePatchEntry const> const entries,
    ustl::views::Span<code_patching::CodePatchBlob const> const blobs, usize const load_bias)
    -> usize {
    code_patching::ArchCodePatchHooks const hooks{
        // physboot patches the loaded kernel image through phys's writable
        // identity mapping before build_kernel_aspace() establishes RX pages,
        // and x86 instruction/data caches are coherent across normal stores
        // followed by the CR3 switch + far/indirect jump at handoff.
        .make_writable = &noop_permission_hook,
        .make_executable = &noop_permission_hook,
        .sync_icache = &noop_permission_hook,
        .select_alternative = &x86_select_alternative,
    };
    return code_patching::apply_code_patches(entries, blobs, hooks, load_bias);
}

} // namespace ours::phys
