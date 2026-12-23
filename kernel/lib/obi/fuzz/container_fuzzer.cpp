/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Coverage-guided fuzz target for //kernel/lib/obi container parsing, item
// materialization (including LZ4 decompression bounds), command-line parsing,
// and memory-config decoding.
#include <obi/command_line_view.hpp>
#include <obi/container_view.hpp>
#include <obi/memory_config_view.hpp>

#include <string_view>
#include <vector>

#include <ours/types.hpp>

namespace {
// Cap materialization buffer so a valid-looking header declaring a multi-GiB
// memory_size does not OOM the fuzz worker; smaller sizes still exercise the
// full copy/decompress/zero-fill paths.
constexpr auto MAX_MATERIALIZE_BYTES = u64{256} * 1024;
} // namespace

// NOLINTNEXTLINE(readability-identifier-naming) -- libFuzzer ABI entry point
extern "C" auto LLVMFuzzerTestOneInput(u8 const *const data, usize const size) -> int {
    // Also exercise raw UTF-8/option command-line parsing directly on the input.
    auto const text = std::string_view{reinterpret_cast<char const *>(data), size};
    if (auto const cmd = obi::CommandLineView::from_text(text); cmd.is_ok()) {
        auto _ = cmd.unwrap().contains("aslr.disabled"); // option lookup probe
    }

    auto const container = obi::ContainerView::from(data, size);
    if (container.is_err()) {
        return 0;
    }

    auto const &view = container.unwrap();
    for (auto i = usize{0}; i < view.item_count(); ++i) {
        auto const entry = view.item(i);
        if (entry.is_err()) {
            continue;
        }
        auto const &item = entry.unwrap();
        auto const name = item.name();
        auto const payload = item.payload();
        [[maybe_unused]]
        auto const touch = name.size() + payload.size();

        if (item.memory_size() <= MAX_MATERIALIZE_BYTES) {
            std::vector<u8> out(static_cast<usize>(item.memory_size()));
            auto _ = item.materialize(out); // malformed compressed payload may return error
        }

        if (auto const cmd = obi::CommandLineView::from(item); cmd.is_ok()) {
            auto _ = cmd.unwrap().contains("kernel.shell"); // cmdline item probe
        }

        if (auto const mem = obi::MemoryConfigView::from(item); mem.is_ok()) {
            auto const &config = mem.unwrap();
            for (auto r = usize{0}; r < config.count(); ++r) {
                auto _ = config.range(r); // memory range validation probe
            }
        }
    }
    return 0;
}
