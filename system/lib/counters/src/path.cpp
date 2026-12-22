/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <ranges>

#include "appender.hpp"
#include <counters/group.hpp>
#include <counters/path.hpp>

namespace counters {
namespace {
    /// |mount| without the slashes it ends in.
    auto trimmed(std::string_view const mount) -> std::string_view {
        return mount.substr(0, mount.find_last_not_of('/') + 1);
    }

    /// Whether |dotted| is a run of segments, each something and with no '/' in it; "" is one only
    /// when |empty_ok|.
    auto is_name(std::string_view const dotted, bool const empty_ok) -> bool {
        if (dotted.empty()) {
            return empty_ok;
        }
        return std::ranges::none_of(dotted | std::views::split('.'), [](auto const part) {
            auto const segment = std::string_view{part};
            return segment.empty() || segment.contains('/');
        });
    }

    /// |mount|, then each segment of |dotted| and then |last| (when not empty), a slash before each.
    auto path_of(std::string_view const mount, std::string_view const dotted,
                 std::string_view const last, bool const empty_ok, std::span<char> const out)
        -> ustl::Option<std::string_view> {
        if (!is_name(dotted, empty_ok)) {
            return ustl::none();
        }
        Appender path(out);
        path.add(trimmed(mount));
        for (auto const part: dotted | std::views::split('.')) {
            path.add("/").add(std::string_view{part});
        }
        if (!last.empty()) {
            path.add("/").add(last);
        }
        if (path.size() == 0) {
            // A mount of "/" with nothing below it.
            path.add("/");
        }
        if (!path.fits()) {
            return ustl::none();
        }
        return ustl::some(path.text());
    }
} // namespace

auto counter_path(std::string_view const mount, std::string_view const dotted,
                  std::span<char> const out) -> ustl::Option<std::string_view> {
    return path_of(mount, dotted, {}, false, out);
}

auto group_path(std::string_view const mount, std::string_view const group,
                std::span<char> const out) -> ustl::Option<std::string_view> {
    return path_of(mount, group, GROUP_FILE, true, out);
}

auto directory_path(std::string_view const mount, std::string_view const group,
                    std::span<char> const out) -> ustl::Option<std::string_view> {
    return path_of(mount, group, {}, true, out);
}
} // namespace counters
