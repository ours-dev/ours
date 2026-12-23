/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <iomanip>
#include <random>
#include <sstream>
#include <string>

#include <cerrno>
#include <cstdlib>

#include <pbt/pbt.hpp>

namespace pbt {
namespace {
    auto parse_u64(char const *const text, u64 &out) -> bool {
        if (text == nullptr || *text == '\0') {
            return false;
        }
        errno = 0;
        char *end = nullptr;
        auto const value = std::strtoull(text, &end, 0);
        if (errno != 0 || end == text || *end != '\0') {
            return false;
        }
        out = static_cast<u64>(value);
        return true;
    }
} // namespace

namespace detail {
    auto derive_iteration_seed(u64 const root_seed, usize const iteration) -> u64 {
        auto rng = Rng(root_seed ^ (static_cast<u64>(iteration) * u64{0x9e3779b97f4a7c15ULL}));
        return rng.next_u64();
    }

    auto format_hex(u64 const value) -> std::string {
        std::ostringstream out;
        out << "0x" << std::hex << std::setfill('0') << std::setw(16) << value;
        return out.str();
    }
} // namespace detail

auto Config::from_env(usize const default_iterations) -> Config {
    auto config = Config{
        .seed = DEFAULT_SEED,
        .iterations = default_iterations,
        .max_shrink_steps = DEFAULT_MAX_SHRINK_STEPS,
    };

    if (auto const *const seed_env = std::getenv("OURS_PBT_SEED"); seed_env != nullptr) {
        if (std::string_view{seed_env} == "random") {
            std::random_device device;
            auto const hi = static_cast<u64>(device());
            auto const lo = static_cast<u64>(device());
            config.seed = (hi << 32) | lo;
        } else {
            u64 parsed = 0;
            if (parse_u64(seed_env, parsed)) {
                config.seed = parsed;
            }
        }
    }

    if (auto const *const iters_env = std::getenv("OURS_PBT_ITERS"); iters_env != nullptr) {
        u64 parsed = 0;
        if (parse_u64(iters_env, parsed) && parsed > 0) {
            config.iterations = static_cast<usize>(parsed);
        }
    }

    return config;
}

auto Report::summary() const -> std::string {
    std::ostringstream out;
    if (passed) {
        out << "[PBT PASS] " << property_name << " (seed=" << detail::format_hex(seed) << ")";
        return out.str();
    }
    out << "[PBT FAIL] " << property_name << " (seed=" << detail::format_hex(seed)
        << ", iter=" << failing_iteration << ", shrunk " << original_steps << " -> " << shrunk_steps
        << " step(s))\n";
    if (!detail.empty()) {
        out << "Reason: " << detail << "\n";
    }
    if (!trace.empty()) {
        out << "Minimal sequence:\n" << trace;
    }
    out << "Reproduce: OURS_PBT_SEED=" << detail::format_hex(seed);
    return out.str();
}

} // namespace pbt
