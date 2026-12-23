/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef TESTING_PBT_HPP
#define TESTING_PBT_HPP 1

#include <ours/types.hpp>

#include <algorithm>
#include <concepts>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// Lightweight, zero-dependency Property-Based and Model-Based Testing library
/// for host tests.
///
/// Every run is deterministic by default so CI stays reproducible. Override the
/// seed or iteration budget at runtime via environment variables:
///   - OURS_PBT_SEED=<hex-or-dec | random>
///   - OURS_PBT_ITERS=<positive-integer>
namespace pbt {

inline constexpr auto DEFAULT_SEED = u64{0x6f7572735f706274ULL};
inline constexpr auto DEFAULT_ITERATIONS = usize{200};
inline constexpr auto DEFAULT_MAX_SHRINK_STEPS = usize{500};

/// Deterministic SplitMix64 PRNG. Each iteration derives a fresh child seed
/// from the root seed so failures reproduce from a single seed + iteration.
class Rng final {
  public:
    explicit constexpr Rng(u64 const seed) : m_state(seed) {}

    [[nodiscard]]
    constexpr auto next_u64() -> u64 {
        m_state += u64{0x9e3779b97f4a7c15ULL};
        auto z = m_state;
        z = (z ^ (z >> 30)) * u64{0xbf58476d1ce4e5b9ULL};
        z = (z ^ (z >> 27)) * u64{0x94d049bb133111ebULL};
        return z ^ (z >> 31);
    }

    /// Uniform integer in [lo, hi] inclusive. Caller must satisfy lo <= hi.
    [[nodiscard]]
    constexpr auto range(u64 const lo, u64 const hi) -> u64 {
        if (lo >= hi) {
            return lo;
        }
        auto const span = hi - lo;
        if (span == ~u64{0}) {
            return next_u64();
        }
        return lo + (next_u64() % (span + 1));
    }

    /// True with probability numerator / denominator (denominator > 0).
    [[nodiscard]]
    constexpr auto coin(u64 const numerator, u64 const denominator) -> bool {
        if (denominator == 0 || numerator == 0) {
            return false;
        }
        if (numerator >= denominator) {
            return true;
        }
        return (next_u64() % denominator) < numerator;
    }

    template <typename T>
    [[nodiscard]]
    auto pick(std::span<T const> const choices) -> T const & {
        auto const idx = static_cast<usize>(range(0, choices.size() - 1));
        return choices[idx];
    }

  private:
    u64 m_state;
};

struct Config final {
    u64 seed = DEFAULT_SEED;
    usize iterations = DEFAULT_ITERATIONS;
    usize max_shrink_steps = DEFAULT_MAX_SHRINK_STEPS;

    /// Loads defaults overridden by OURS_PBT_SEED and OURS_PBT_ITERS.
    [[nodiscard]]
    static auto from_env(usize default_iterations = DEFAULT_ITERATIONS) -> Config;
};

/// Result of evaluating a single property or state-machine sequence.
struct Outcome final {
    bool ok = true;
    std::string detail;

    [[nodiscard]]
    static auto pass() -> Outcome {
        return Outcome{.ok = true, .detail = {}};
    }

    [[nodiscard]]
    static auto fail(std::string message) -> Outcome {
        return Outcome{.ok = false, .detail = std::move(message)};
    }
};

struct Report final {
    bool passed = true;
    std::string property_name;
    u64 seed = 0;
    usize failing_iteration = 0;
    usize original_steps = 0;
    usize shrunk_steps = 0;
    std::string detail;
    std::string trace;

    [[nodiscard]]
    static auto pass(std::string_view const name, u64 const root_seed) -> Report {
        return Report{
            .passed = true,
            .property_name = std::string(name),
            .seed = root_seed,
            .failing_iteration = 0,
            .original_steps = 0,
            .shrunk_steps = 0,
            .detail = {},
            .trace = {},
        };
    }

    [[nodiscard]]
    auto summary() const -> std::string;
};

namespace detail {
    [[nodiscard]]
    auto derive_iteration_seed(u64 root_seed, usize iteration) -> u64;

    [[nodiscard]]
    auto format_hex(u64 value) -> std::string;
} // namespace detail

/// Evaluates `property(input)` over `config.iterations` generated inputs.
template <typename Gen, typename Prop, typename Format>
[[nodiscard]]
auto for_all(std::string_view const name, Config const &config, Gen &&generate, Prop &&property,
             Format &&format_input) -> Report {
    for (auto iter = usize{0}; iter < config.iterations; ++iter) {
        auto rng = Rng(detail::derive_iteration_seed(config.seed, iter));
        auto const input = generate(rng);
        auto const outcome = property(input);
        if (!outcome.ok) {
            return Report{
                .passed = false,
                .property_name = std::string(name),
                .seed = config.seed,
                .failing_iteration = iter,
                .original_steps = 1,
                .shrunk_steps = 1,
                .detail = outcome.detail,
                .trace = format_input(input),
            };
        }
    }
    return Report::pass(name, config.seed);
}

/// Runs randomized operation sequences against a model/SUT checker, then shrinks
/// the first failing sequence via bounded delta debugging (ddmin) to find a
/// minimal reproducing trace.
template <typename Op, typename MakeSeq, typename RunSeq, typename FormatOp>
[[nodiscard]]
auto check_state_machine(std::string_view const name, Config const &config, MakeSeq &&make_seq,
                         RunSeq &&run_seq, FormatOp &&format_op) -> Report {
    for (auto iter = usize{0}; iter < config.iterations; ++iter) {
        auto rng = Rng(detail::derive_iteration_seed(config.seed, iter));
        auto sequence = std::vector<Op>(make_seq(rng));
        auto failing = run_seq(std::span<Op const>{sequence});
        if (failing.ok) {
            continue;
        }

        auto const original_size = sequence.size();
        auto shrunk = std::move(sequence);
        auto shrunk_outcome = std::move(failing);
        auto shrink_steps = usize{0};

        // Delta-debugging shrinking: remove progressively smaller contiguous
        // chunks while the failure still reproduces, stopping at fixpoint or
        // when max_shrink_steps is exhausted.
        auto chunk = shrunk.size() / 2;
        if (chunk == 0 && shrunk.size() > 1) {
            chunk = 1;
        }
        while (chunk > 0 && shrunk.size() > 1 && shrink_steps < config.max_shrink_steps) {
            auto reduced = false;
            auto pos = usize{0};
            while (pos < shrunk.size() && shrunk.size() > 1 &&
                   shrink_steps < config.max_shrink_steps) {
                auto const end = std::min(pos + chunk, shrunk.size());
                if (end - pos >= shrunk.size()) {
                    pos = end;
                    continue;
                }
                std::vector<Op> candidate;
                candidate.reserve(shrunk.size() - (end - pos));
                candidate.insert(candidate.end(), shrunk.begin(),
                                 shrunk.begin() + static_cast<std::ptrdiff_t>(pos));
                candidate.insert(candidate.end(), shrunk.begin() + static_cast<std::ptrdiff_t>(end),
                                 shrunk.end());
                ++shrink_steps;
                auto probe = run_seq(std::span<Op const>{candidate});
                if (!probe.ok) {
                    shrunk = std::move(candidate);
                    shrunk_outcome = std::move(probe);
                    reduced = true;
                    // Re-probe at the same position because the tail shifted left.
                } else {
                    pos = end;
                }
            }
            if (!reduced) {
                chunk /= 2;
            } else if (chunk > shrunk.size() / 2 && shrunk.size() > 1) {
                chunk = std::max(usize{1}, shrunk.size() / 2);
            }
        }

        std::ostringstream trace;
        for (auto idx = usize{0}; idx < shrunk.size(); ++idx) {
            trace << "  " << idx << ": " << format_op(shrunk[idx]) << "\n";
        }

        return Report{
            .passed = false,
            .property_name = std::string(name),
            .seed = config.seed,
            .failing_iteration = iter,
            .original_steps = original_size,
            .shrunk_steps = shrunk.size(),
            .detail = shrunk_outcome.detail,
            .trace = trace.str(),
        };
    }

    return Report::pass(name, config.seed);
}

} // namespace pbt

#endif // #ifndef TESTING_PBT_HPP
