/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "filesystem.hpp"

#include <ours/vdso.hpp>
#include <ours/vmo.hpp>

#include <algorithm>
#include <ranges>
#include <utility>

namespace memfs {
namespace {
    using ours::Status;
    using ours::Uandle;

    constexpr auto whole_pages(u64 const bytes) -> u64 {
        return (bytes + PAGE_SIZE - 1) / PAGE_SIZE * PAGE_SIZE;
    }
} // namespace

OpenNode::OpenNode(Filesystem &filesystem, NodeId const id) : m_filesystem(&filesystem), m_id(id) {
    m_filesystem->node(m_id).holders += 1;
}

OpenNode::OpenNode(OpenNode &&other) noexcept
    : m_filesystem(std::exchange(other.m_filesystem, nullptr)), m_id(other.m_id) {}

auto OpenNode::operator=(OpenNode &&other) noexcept -> OpenNode & {
    if (this != &other) {
        let_go();
        m_filesystem = std::exchange(other.m_filesystem, nullptr);
        m_id = other.m_id;
    }
    return *this;
}

OpenNode::~OpenNode() {
    let_go();
}

auto OpenNode::let_go() -> void {
    if (m_filesystem == nullptr) {
        return;
    }
    auto &node = m_filesystem->node(m_id);
    node.holders -= 1;
    m_filesystem->recycle(node);
}

auto OpenNode::clone() const -> OpenNode {
    return {*m_filesystem, m_id};
}

auto OpenNode::kind() const -> NodeKind {
    return m_filesystem->node(m_id).kind;
}

auto OpenNode::open(std::string_view const path) const -> ustl::Result<OpenNode, Status> {
    auto const found = m_filesystem->walk(m_id, path);
    if (found.is_err()) {
        return ustl::err(found.unwrap_err());
    }
    return ustl::ok(OpenNode{*m_filesystem, *found});
}

auto OpenNode::create(std::string_view const path, NodeKind const kind) const
    -> ustl::Result<OpenNode, Status> {
    if (m_filesystem->walk(m_id, path).is_ok()) {
        return ustl::err(Status::AlreadyExists);
    }
    auto const place = m_filesystem->locate(m_id, path);
    if (place.is_err()) {
        return ustl::err(place.unwrap_err());
    }
    // A directory whose name is gone is freed with its last holder, and an entry in it would be
    // left with no directory.
    if (place->directory != NodeId::Root && m_filesystem->node(place->directory).parent.is_none()) {
        return ustl::err(Status::NotFound);
    }
    auto &nodes = m_filesystem->m_nodes;
    auto const free = std::ranges::find_if_not(nodes, &Filesystem::Node::in_use);
    if (free == nodes.end()) {
        return ustl::err(Status::NoResource);
    }
    free->parent = ustl::some(place->directory);
    free->kind = kind;
    free->name_size = static_cast<u8>(place->name.size());
    std::ranges::copy(place->name, free->name.begin());
    return ustl::ok(OpenNode{*m_filesystem, static_cast<NodeId>(free - nodes.begin())});
}

auto OpenNode::unlink(std::string_view const path) const -> Status {
    auto const place = m_filesystem->locate(m_id, path);
    if (place.is_err()) {
        return place.unwrap_err();
    }
    auto const found = m_filesystem->find(*place);
    if (found.is_err()) {
        return found.unwrap_err();
    }
    if (std::ranges::any_of(m_filesystem->m_nodes,
                            [&](auto const &node) { return node.is_in(*found); })) {
        return Status::NotEmpty;
    }
    auto &node = m_filesystem->node(*found);
    node.parent = ustl::NONE;
    m_filesystem->recycle(node);
    return Status::Ok;
}

auto OpenNode::entry_from(u64 const cursor) const -> ustl::Option<Entry> {
    // Cursor 0 is ".", and each node's place in the pool, plus one, is its own.
    if (cursor == 0) {
        return ustl::some(Entry{.name = ".", .kind = NodeKind::Directory, .next = 1});
    }
    auto const &nodes = m_filesystem->m_nodes;
    for (auto index = cursor - 1; index < nodes.size(); ++index) {
        auto const &node = nodes[index];
        if (node.is_in(m_id)) {
            return ustl::some(
                Entry{.name = node.name_view(), .kind = node.kind, .next = index + 2});
        }
    }
    return ustl::NONE;
}

auto OpenNode::read(u64 const offset, std::span<u8> const out) const
    -> ustl::Result<usize, Status> {
    auto const &file = m_filesystem->node(m_id);
    if (offset >= file.size || out.empty()) {
        return ustl::ok(usize{0});
    }
    auto const size = static_cast<usize>(std::min<u64>(out.size(), file.size - offset));
    if (auto const status = ours::vmo_read(file.vmo, out.data(), offset, size);
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(size);
}

auto OpenNode::write(u64 const offset, std::span<u8 const> const bytes) const
    -> ustl::Result<usize, Status> {
    if (bytes.empty()) {
        return ustl::ok(usize{0});
    }
    auto &file = m_filesystem->node(m_id);
    auto &used = m_filesystem->m_used;
    // The pages the file has are its own to fill; past them, what no file has taken. At most the
    // capacity, which is the VMO's size, so the write below stays inside it.
    auto const limit = whole_pages(file.size) + (m_filesystem->m_capacity - used);
    if (offset >= limit) {
        return ustl::err(Status::NoSpace);
    }
    if (file.vmo == Uandle::Invalid) {
        auto vmo = Uandle::Invalid;
        if (auto const status =
                ours::vmo_create(m_filesystem->m_capacity, ours::VmoOptions::None, &vmo);
            status != Status::Ok) {
            return ustl::err(status);
        }
        file.vmo = vmo;
    }
    auto const size = static_cast<usize>(std::min<u64>(bytes.size(), limit - offset));
    if (auto const status = ours::vmo_write(file.vmo, bytes.data(), offset, size);
        status != Status::Ok) {
        return ustl::err(status);
    }
    auto const grown = std::max(file.size, offset + size);
    used += whole_pages(grown) - whole_pages(file.size);
    file.size = grown;
    return ustl::ok(size);
}

auto OpenNode::truncate() const -> void {
    m_filesystem->empty(m_filesystem->node(m_id));
}

Filesystem::Filesystem(u64 const capacity) : m_capacity(capacity) {
    // The root has no name to keep it, so the filesystem itself is a holder.
    node(NodeId::Root).holders = 1;
}

auto Filesystem::root() -> OpenNode {
    return {*this, NodeId::Root};
}

auto Filesystem::find(Place const place) const -> ustl::Result<NodeId, Status> {
    auto const found = std::ranges::find_if(m_nodes, [&](Node const &node) {
        return node.is_in(place.directory) && node.name_view() == place.name;
    });
    if (found == m_nodes.end()) {
        return ustl::err(Status::NotFound);
    }
    return ustl::ok(static_cast<NodeId>(found - m_nodes.begin()));
}

auto Filesystem::walk(NodeId const from, std::string_view const path) const
    -> ustl::Result<NodeId, Status> {
    if (path == ".") {
        return ustl::ok(from);
    }
    auto at = from;
    for (auto const segment: std::views::split(path, '/')) {
        if (m_nodes[std::to_underlying(at)].kind != NodeKind::Directory) {
            return ustl::err(Status::NotDir);
        }
        auto const found = find({.directory = at, .name = std::string_view{segment}});
        if (found.is_err()) {
            return found;
        }
        at = *found;
    }
    return ustl::ok(at);
}

auto Filesystem::locate(NodeId const from, std::string_view const path) const
    -> ustl::Result<Place, Status> {
    auto const slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ustl::ok(Place{.directory = from, .name = path});
    }
    auto const directory = walk(from, path.substr(0, slash));
    if (directory.is_err()) {
        return ustl::err(directory.unwrap_err());
    }
    if (m_nodes[std::to_underlying(*directory)].kind != NodeKind::Directory) {
        return ustl::err(Status::NotDir);
    }
    return ustl::ok(Place{.directory = *directory, .name = path.substr(slash + 1)});
}

auto Filesystem::empty(Node &file) -> void {
    m_used -= whole_pages(file.size);
    file.size = 0;
    // Closing Invalid, an empty file's, does nothing.
    auto _ = ours::uandle_close(std::exchange(file.vmo, Uandle::Invalid));
}

auto Filesystem::recycle(Node &node) -> void {
    if (node.in_use()) {
        return;
    }
    empty(node);
    node = Node{};
}
} // namespace memfs
