/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PHYS_CODE_PATCHING_HPP
#define OURS_PHYS_CODE_PATCHING_HPP 1

#include <ours/types.hpp>

#include <lib/code_patching/code_patching.hpp>
#include <ustl/views/span.hpp>

namespace ours::phys {

/// Architecture-specific boot-time kernel code-patching entry point.
///
/// Invoked by `physboot` after the kernel ELF segments have been copied into
/// identity-mapped writable physical memory and relocated, before read-only
/// executable virtual mappings are installed.  `load_bias` maps each link-time
/// `CodePatchEntry::patch_site` onto its physical address in the loaded image.
[[nodiscard]]
auto arch_apply_kernel_code_patches(ustl::views::Span<code_patching::CodePatchEntry const> entries,
                                    ustl::views::Span<code_patching::CodePatchBlob const> blobs,
                                    usize load_bias) -> usize;

} // namespace ours::phys

#endif // OURS_PHYS_CODE_PATCHING_HPP
