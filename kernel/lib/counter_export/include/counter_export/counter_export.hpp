/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTER_EXPORT_COUNTER_EXPORT_HPP
#define COUNTER_EXPORT_COUNTER_EXPORT_HPP 1

#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_object_physical.hpp>
#include <ours/status.hpp>

#include <ustl/rc.hpp>
#include <ustl/result.hpp>

/// The kernel's measurement counters (gktl::Counter) as the two VMOs <ours/counters.hpp> describes.
/// They are mm objects, with no handle and so no rights: a program that reads them holds a handle
/// the caller makes, and the caller keeps it from writing.
namespace counter_export {
/// One VMO over the counter pages of every CPU, for a program that reports the kernel's
/// measurements. CPU c's counters are the bytes [c * S, (c + 1) * S) with S
/// gktl::Counter::storage_bytes(), and a counter's count is at its offset() in that. The pages are
/// the counters' own, in each CPU's unit, so a count is current as of the read and nothing is
/// copied; the VMO is cached, as the kernel maps those frames, and pinned. InvArgs when the pages of
/// the units do not fit a VMO's runs (MAX_RUNS), which a unit whose pages are physically scattered
/// can cause; BadState for a page the kernel cannot translate or one that is not a whole page.
[[nodiscard]]
auto make_counts() -> ustl::Result<ustl::Arc<ours::mm::VmObjectPhysical>, ours::Status>;

/// The VMO that goes with make_counts(): a copy of the kernel's counter descriptors behind a
/// header, in the layout of <ours/counters.hpp>. BadState when the descriptors and the counters'
/// slots do not match one for one, since then an index would name the wrong count; the status of
/// the VMO's creation, such as OutOfMem, when it cannot be made.
[[nodiscard]]
auto make_names() -> ustl::Result<ustl::Arc<ours::mm::VmObjectPaged>, ours::Status>;
} // namespace counter_export

#endif // #ifndef COUNTER_EXPORT_COUNTER_EXPORT_HPP
