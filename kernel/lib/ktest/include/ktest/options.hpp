/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Run options: the `name=value` words the `ktest` command was given besides its
// selection. They exist for the few tests whose behaviour needs a value per
// run -- a round count, a size -- and a test that reads one always supplies a
// fallback, so `ktest all` and a bare `ktest <filter>` still run the ordinary
// configuration. Free of kernel headers, so the host tests exercise the same
// table.
#ifndef KTEST_OPTIONS_HPP
#define KTEST_OPTIONS_HPP 1

#include <ktest/active_test.hpp>
#include <ktest/format.hpp>

#include <span>
#include <string_view>

#include <gktl/options.hpp>

namespace ktest {

/// A run carries at most this many options: the console passes at most 16
/// arguments including the command and the selection, and every table here is
/// fixed-size.
inline constexpr usize MAX_RUN_OPTIONS = 14;

/// The `name=value` words one run carried, in the order given: a bare `name`
/// is a presence-only option with an empty value. The runner fills the table
/// once before the first test and the tests only read it, through
/// ktest::options(). The values point into the console line, so they are only
/// valid while the run is.
class TestOptions final {
  public:
    struct Entry {
        std::string_view name;
        std::string_view value;
    };

    constexpr TestOptions() noexcept = default;

    /// Appends one word. False when the table is full.
    [[nodiscard]]
    constexpr auto add(std::string_view const name, std::string_view const value) -> bool {
        if (m_count == MAX_RUN_OPTIONS) {
            return false;
        }
        m_entries[m_count] = Entry{.name = name, .value = value};
        ++m_count;
        return true;
    }

    /// Whether the run was given |name|.
    [[nodiscard]]
    constexpr auto has(std::string_view const name) const -> bool {
        return find(name) != nullptr;
    }

    /// |name|'s value, or |fallback| when the run did not carry it. A name
    /// given twice answers with its first value.
    [[nodiscard]]
    constexpr auto get(std::string_view const name, std::string_view const fallback = {}) const
        -> std::string_view {
        auto const *const found = find(name);
        if (found == nullptr) {
            return fallback;
        }
        return found->value;
    }

    /// |name| parsed as an unsigned decimal, or |fallback| when the run did
    /// not carry it. A value that is not a number is reported as a framework
    /// error and |fallback| is used, so the run fails on the report rather
    /// than on a silently different test. An empty value and a non-number are
    /// different console lines, so the caller can say which shape it saw.
    [[nodiscard]]
    auto get_usize(std::string_view const name, usize const fallback) const -> usize {
        auto const *const found = find(name);
        if (found == nullptr) {
            return fallback;
        }
        auto const parsed = gktl::parse_u64(found->value);
        if (parsed.is_ok()) {
            return static_cast<usize>(parsed.unwrap());
        }
        char storage[internal::MESSAGE_ROOM];
        auto buffer = internal::make_buffer(storage, sizeof(storage));
        internal::append(buffer, "option \"");
        internal::append(buffer, name);
        if (found->value.empty()) {
            internal::append(buffer, "\" needs a number");
        } else {
            internal::append(buffer, "\" is not a number: \"");
            internal::append(buffer, found->value);
            internal::append(buffer, "\"");
        }
        internal::framework_error(internal::finish(buffer).data());
        return fallback;
    }

    /// Every word, in the order given, for the runner's OPTION lines.
    [[nodiscard]]
    constexpr auto entries() const -> std::span<Entry const> {
        return std::span<Entry const>{m_entries, m_count};
    }

  private:
    [[nodiscard]]
    constexpr auto find(std::string_view const name) const -> Entry const * {
        for (auto const &entry: entries()) {
            if (entry.name == name) {
                return &entry;
            }
        }
        return nullptr;
    }

    Entry m_entries[MAX_RUN_OPTIONS]{};
    usize m_count{};
};

/// The options of the run in progress, for the tests to read. Every reader
/// supplies a fallback of its own, so `ktest all` and a bare filter run still
/// run the ordinary configuration.
[[nodiscard]]
auto options() -> TestOptions const &;

} // namespace ktest

#endif // #ifndef KTEST_OPTIONS_HPP
