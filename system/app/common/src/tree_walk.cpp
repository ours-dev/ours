/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/vdso.hpp>

#include <app/tree_walk.hpp>
#include <fsio/fsio.hpp>

namespace app {
using ours::Status;
using prot::io::DirentType;
using prot::io::Flags;

TreeWalk::TreeWalk() : m_path(Path::parse("/").unwrap()) {}

TreeWalk::~TreeWalk() {
    while (m_depth != 0) {
        leave();
    }
}

auto TreeWalk::start(Path const &root) -> void {
    while (m_depth != 0) {
        leave();
    }
    m_path = root;
    m_relative_at = root.view().size();
    // The '/' between the two is the root's own when that is "/".
    if (root.view() != "/") {
        m_relative_at += 1;
    }
    m_step = Step::Enter;
}

auto TreeWalk::next() -> ustl::Result<ustl::Option<Entry>, Failure> {
    if (m_step == Step::Enter) {
        m_step = Step::GoUp;
        if (auto const status = enter(); status != Status::Ok) {
            return fail(status);
        }
        m_step = Step::Read;
    }
    while (m_depth != 0) {
        if (m_step == Step::GoUp) {
            m_path.pop();
            m_step = Step::Read;
        }
        auto &level = m_levels[m_depth - 1];
        auto const entry = level.entries.next();
        if (entry.is_err()) {
            leave();
            return fail(entry.unwrap_err());
        }
        if (entry->is_none()) {
            auto const filled = fsio::read_dirents(level.directory, level.page);
            if (filled.is_err()) {
                leave();
                return fail(filled.unwrap_err());
            }
            if (*filled == 0) {
                leave();
                continue;
            }
            level.entries = prot::io::DirentReader(std::span{level.page}.first(*filled));
            continue;
        }
        auto const &[_, type, name] = **entry;
        if (name == "." || name == "..") {
            continue;
        }
        // One name goes down one directory, which is what GoUp takes back.
        if (name.contains('/')) {
            return fail(Status::BadPath);
        }
        if (auto const status = m_path.push(name); status != Status::Ok) {
            return fail(status);
        }
        if (type == DirentType::Directory) {
            m_step = Step::Enter;
        } else {
            m_step = Step::GoUp;
        }
        return ustl::ok(ustl::some(Entry{
            .path = m_path.view(), .relative = m_path.view().substr(m_relative_at), .type = type}));
    }
    return ustl::ok(ustl::Option<Entry>{ustl::NONE});
}

auto TreeWalk::enter() -> Status {
    if (m_depth == MAX_DEPTH) {
        return Status::NoResource;
    }
    auto const directory =
        fsio::open(m_path.view(), Flags::ProtocolDirectory | Flags::PermEnumerate);
    if (directory.is_err()) {
        return directory.unwrap_err();
    }
    auto &level = m_levels[m_depth];
    level.directory = *directory;
    level.entries = prot::io::DirentReader({});
    m_depth += 1;
    return Status::Ok;
}

auto TreeWalk::leave() -> void {
    m_depth -= 1;
    // The server sees the connection go; there is nothing else to learn from closing it.
    auto _ = ours::uandle_close(m_levels[m_depth].directory);
    m_step = Step::GoUp;
}

auto TreeWalk::fail(Status const status) const -> ustl::ErrValue<Failure> {
    return ustl::err(Failure{.path = m_path.view(), .status = status});
}
} // namespace app
