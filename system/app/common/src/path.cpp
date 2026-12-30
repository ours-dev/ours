/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <ranges>

#include <app/path.hpp>

namespace app {
using ours::Status;

auto Path::parse(std::string_view const text) -> ustl::Result<Path, Status> {
    if (!text.starts_with('/')) {
        return ustl::err(Status::NotFound);
    }
    auto clean = fsio::PathBuffer{};
    if (auto const status = fsio::clean_path(text, clean); status != Status::Ok) {
        return ustl::err(status);
    }
    auto path = Path{};
    std::ranges::copy(clean.view(), path.m_chars.begin());
    path.m_size = clean.view().size();
    return ustl::ok(path);
}

auto Path::name() const -> std::string_view {
    return view().substr(view().rfind('/') + 1);
}

auto Path::is_at_or_below(Path const &directory) const -> bool {
    if (!view().starts_with(directory.view())) {
        return false;
    }
    // "/a" starts "/ab" too: what follows has to be a name of its own. "/" ends with its '/'.
    auto const rest = view().substr(directory.m_size);
    return rest.empty() || rest.starts_with('/') || directory.view() == "/";
}

auto Path::push(std::string_view const relative) -> Status {
    auto const is_name = [](auto const &segment) {
        auto const name = std::string_view{segment};
        return !name.empty() && name != "." && name != "..";
    };
    // Splitting an empty text gives no name at all.
    if (relative.empty() || !std::ranges::all_of(std::views::split(relative, '/'), is_name)) {
        return Status::BadPath;
    }
    auto const separator = view() == "/" ? std::string_view{} : std::string_view{"/"};
    if (relative.size() + separator.size() > m_chars.size() - m_size) {
        return Status::BadPath;
    }
    for (auto const piece: {separator, relative}) {
        std::ranges::copy(piece, m_chars.data() + m_size);
        m_size += piece.size();
    }
    return Status::Ok;
}

auto Path::pop() -> void {
    m_size = std::max(view().rfind('/'), usize{1});
}
} // namespace app
