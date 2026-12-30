/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "fake_fsio.hpp"

#include <ours/vdso.hpp>

#include <algorithm>
#include <span>

#include <fsio/fsio.hpp>

namespace fake {
auto files() -> Files & {
    static auto FILES = Files{};
    return FILES;
}

namespace {
    auto asks_for(prot::io::Flags const flags, prot::io::Flags const wanted) -> bool {
        return (flags & wanted) != prot::io::Flags::None;
    }

    /// The node |handle| is open on, or what the first call on it answers.
    auto node_of(ours::Uandle const handle) -> ustl::Result<Node *, ours::Status> {
        auto const open = files().open.find(handle);
        if (open == files().open.end()) {
            return ustl::err(ours::Status::BadHandle);
        }
        auto const node = files().nodes.find(open->second.path);
        if (node == files().nodes.end()) {
            return ustl::err(ours::Status::NotFound);
        }
        if (node->second.opens != ours::Status::Ok) {
            return ustl::err(node->second.opens);
        }
        using prot::io::Flags;
        auto const flags = open->second.flags;
        if (node->second.pages.has_value()) {
            if (asks_for(flags, Flags::ProtocolFile)) {
                return ustl::err(ours::Status::NotFile);
            }
        } else if (asks_for(flags, Flags::ProtocolDirectory)) {
            return ustl::err(ours::Status::NotDir);
        }
        return ustl::ok(&node->second);
    }
} // namespace
} // namespace fake

namespace fsio {
using ours::Status;
using ours::Uandle;

auto open(std::string_view const path, prot::io::Flags const flags)
    -> ustl::Result<Uandle, Status> {
    using prot::io::Flags;

    auto &files = fake::files();
    if (fake::asks_for(flags, Flags::FlagMaybeCreate)) {
        auto const [node, is_new] = files.nodes.try_emplace(std::string{path});
        if (is_new && fake::asks_for(flags, Flags::ProtocolDirectory)) {
            node->second.pages.emplace();
        }
    }
    if (auto const node = files.nodes.find(path); fake::asks_for(flags, Flags::FileTruncate) &&
                                                  node != files.nodes.end() &&
                                                  node->second.opens == Status::Ok) {
        node->second.bytes.clear();
    }
    files.opened += 1;
    auto const handle = static_cast<Uandle>(files.opened);
    files.open.emplace(handle, fake::Files::Open{.path = std::string{path}, .flags = flags});
    return ustl::ok(handle);
}

auto read_dirents(Uandle const directory, std::span<u8> const buffer)
    -> ustl::Result<usize, Status> {
    auto const node = fake::node_of(directory);
    if (node.is_err()) {
        return ustl::err(node.unwrap_err());
    }
    // An open that names no kind reaches a file too, which has no listing.
    if (!(*node)->pages.has_value()) {
        return ustl::err(Status::PeerClosed);
    }
    auto const &pages = *(*node)->pages;
    auto &position = fake::files().open.at(directory).position;
    if (position == pages.size()) {
        if ((*node)->ends != Status::Ok) {
            return ustl::err((*node)->ends);
        }
        return ustl::ok(usize{0});
    }
    auto writer = prot::io::DirentWriter(buffer);
    for (auto const &entry: pages[position]) {
        if (writer.append(entry) != Status::Ok) {
            return ustl::err(Status::BufferTooSmall);
        }
    }
    position += 1;
    auto size = writer.written().size();
    if (position == pages.size()) {
        std::ranges::copy((*node)->torn, buffer.begin() + static_cast<std::ptrdiff_t>(size));
        size += (*node)->torn.size();
    }
    return ustl::ok(size);
}

auto read(Uandle const file, std::span<u8> const buffer) -> ustl::Result<usize, Status> {
    auto const node = fake::node_of(file);
    if (node.is_err()) {
        return ustl::err(node.unwrap_err());
    }
    auto &position = fake::files().open.at(file).position;
    if (position >= (*node)->breaks_at) {
        return ustl::err(Status::PeerClosed);
    }
    auto const rest = std::string_view{(*node)->bytes}.substr(position);
    auto const size =
        std::min({rest.size(), buffer.size(), (*node)->step, (*node)->breaks_at - position});
    std::ranges::copy(rest.substr(0, size), buffer.begin());
    position += size;
    return ustl::ok(size);
}

auto write(Uandle const file, std::span<u8 const> const data) -> ustl::Result<usize, Status> {
    auto const node = fake::node_of(file);
    if (node.is_err()) {
        return ustl::err(node.unwrap_err());
    }
    if (data.size() > prot::io::MAX_TRANSFER_SIZE) {
        return ustl::err(Status::InvArgs);
    }
    auto &bytes = (*node)->bytes;
    auto const size = std::min({data.size(), (*node)->step, (*node)->room - bytes.size()});
    if (size == 0 && !data.empty() && (*node)->step != 0) {
        return ustl::err(Status::NoSpace);
    }
    bytes.append(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(size));
    return ustl::ok(size);
}

auto close(Uandle const handle) -> Status {
    auto const node = fake::node_of(handle);
    auto _ = ours::uandle_close(handle);
    if (node.is_err()) {
        return node.unwrap_err();
    }
    return (*node)->closes;
}
} // namespace fsio

auto ours::uandle_close(Uandle const handle) -> Status {
    if (fake::files().open.erase(handle) == 0) {
        return Status::BadHandle;
    }
    return Status::Ok;
}
