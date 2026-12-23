/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Coverage-guided fuzz target for //system/lib/component binary manifest
// decoding. Every decoded view (program, args, children, capabilities, uses,
// offers, exposes) must stay strictly within the input buffer bounds.
#include <component/decl.hpp>

#include <span>

#include <cstdio>
#include <cstdlib>

#include <ours/types.hpp>

namespace {
auto fuzz_check(bool const condition, char const *const message) -> void {
    if (!condition) {
        std::fprintf(stderr, "manifest_fuzzer invariant failed: %s\n", message);
        std::abort();
    }
}

auto touch_view(std::string_view const view, usize &checksum) -> void {
    checksum += view.size();
    if (!view.empty()) {
        checksum += static_cast<usize>(static_cast<u8>(view.front()));
        checksum += static_cast<usize>(static_cast<u8>(view.back()));
    }
}
} // namespace

// NOLINTNEXTLINE(readability-identifier-naming) -- libFuzzer ABI entry point
extern "C" auto LLVMFuzzerTestOneInput(u8 const *const data, usize const size) -> int {
    auto const input = std::span<u8 const>{data, size};
    auto const decoded = component::Decl::decode(input);
    if (decoded.is_err()) {
        return 0;
    }

    auto const &decl = decoded.unwrap();
    [[maybe_unused]]
    auto checksum = usize{0};
    if (auto const prog = decl.program(); prog.is_some()) {
        touch_view(prog->binary, checksum);
    }
    for (auto const arg: decl.args()) {
        touch_view(arg, checksum);
    }
    auto const child_count = decl.children().size();
    for (auto const child: decl.children()) {
        touch_view(child.name, checksum);
        touch_view(child.url, checksum);
    }
    for (auto const cap: decl.capabilities()) {
        touch_view(cap.name, checksum);
        touch_view(cap.type, checksum);
        touch_view(cap.path, checksum);
        fuzz_check(!cap.type.empty() || cap.name.empty(), "capability type invariant");
    }
    for (auto const use: decl.uses()) {
        touch_view(use.source_name, checksum);
        touch_view(use.target_path, checksum);
        touch_view(use.subdir, checksum);
        touch_view(use.type, checksum);
        if (use.source.kind == component::RefKind::Child) {
            fuzz_check(use.source.child < child_count, "use child index out of bounds");
        }
    }
    for (auto const offer: decl.offers()) {
        touch_view(offer.source_name, checksum);
        touch_view(offer.target_name, checksum);
        touch_view(offer.subdir, checksum);
        if (offer.source.kind == component::RefKind::Child) {
            fuzz_check(offer.source.child < child_count, "offer source child out of bounds");
        }
        if (offer.target.kind == component::RefKind::Child) {
            fuzz_check(offer.target.child < child_count, "offer target child out of bounds");
        }
    }
    for (auto const expose: decl.exposes()) {
        touch_view(expose.source_name, checksum);
        touch_view(expose.target_name, checksum);
        touch_view(expose.subdir, checksum);
        if (expose.source.kind == component::RefKind::Child) {
            fuzz_check(expose.source.child < child_count, "expose source child out of bounds");
        }
    }
    return 0;
}
