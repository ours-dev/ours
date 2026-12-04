/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PHYS_KERNEL_PACKAGE_LOADER_HPP
#define OURS_PHYS_KERNEL_PACKAGE_LOADER_HPP 1

#include <ours/compiler.hpp>
#include <ours/phys/kernel_package_handoff.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <string_view>

#include <bootfs/view.hpp>
#include <ustl/views/span.hpp>

namespace ours::phys {
/// Resolves the kernel ELF from the kernel-package BootFS that physload
/// already materialized (PhysLoadHandoff::kernel_storage_base/size):
/// it views the decompressed BootFS directly and locates the kernel
/// image inside the `kernel.name` directory (the fixed file-name
/// vocabulary — image.elf / code-patches — is owned by
/// KernelPackage).
class KernelPackageLoader final {
  public:
    using Bytes = ustl::views::Span<u8 const>;

    /// `storage` is the materialized kernel package (must stay alive), and
    /// its range is carried on to the kernel handoff as kernel_storage;
    /// `package_base`/`package_size` describe the retained outer OBI
    /// range carried on as well; `kernel_dir` is the BootFS directory named
    /// by `kernel.name` (e.g. "vmours").
    auto init(Bytes storage, PhysAddr package_base, usize package_size, std::string_view kernel_dir)
        -> Status;

    [[nodiscard]]
    auto kernel() const -> Bytes {
        return kernel_;
    }

    [[nodiscard]]
    auto code_patches() const -> Bytes {
        return m_code_patches;
    }

    [[nodiscard]]
    auto code_patch_alternatives() const -> Bytes {
        return m_code_patch_alternatives;
    }

    [[nodiscard]]
    auto handoff() const -> BootPackageHandoff const & {
        return handoff_;
    }

  private:
    [[nodiscard]]
    static auto handoff_payload(Bytes payload) -> PackagePayloadHandoff;

    Bytes kernel_;
    Bytes m_code_patches;
    Bytes m_code_patch_alternatives;
    BootPackageHandoff handoff_;
};
} // namespace ours::phys

#endif // OURS_PHYS_KERNEL_PACKAGE_LOADER_HPP
