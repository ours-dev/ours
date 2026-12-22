/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <span>
#include <utility>

#include <counters/file_text.hpp>
#include <counters_service/handler.hpp>

namespace counters_service {
namespace {
    using ours::Status;
    using prot::io::Flags;

    /// What a connection to a counter must not ask for: the counters are the kernel's, and nothing
    /// here changes them.
    constexpr auto NOT_READING = Flags::PermWriteBytes | Flags::PermExecute |
                                 Flags::PermUpdateAttributes | Flags::PermModifyDirectory |
                                 Flags::PermInheritWrite | Flags::PermInheritExecute;

    /// What a connection to the directory stands for, which is all the handler keeps of it: a node
    /// of the tree, and optional special file bits (.group, .names, .counts).
    class Cookie final {
      public:
        [[nodiscard]]
        static constexpr auto of(counters::NodeId const node) -> Cookie {
            return Cookie{std::to_underlying(node)};
        }

        [[nodiscard]]
        static constexpr auto group_file_of(counters::NodeId const node) -> Cookie {
            return Cookie{GROUP_FILE_BIT | std::to_underlying(node)};
        }

        [[nodiscard]]
        static constexpr auto names_vmo_file() -> Cookie {
            return Cookie{NAMES_FILE_BIT};
        }

        [[nodiscard]]
        static constexpr auto counts_vmo_file() -> Cookie {
            return Cookie{COUNTS_FILE_BIT};
        }

        /// A cookie the Server gave back, which is one this handler made.
        [[nodiscard]]
        static constexpr auto from_raw(u64 const raw) -> Cookie {
            return Cookie{raw};
        }

        [[nodiscard]]
        constexpr auto raw() const -> u64 {
            return m_bits;
        }

        [[nodiscard]]
        constexpr auto node() const -> counters::NodeId {
            return counters::NodeId{static_cast<u32>(m_bits)};
        }

        [[nodiscard]]
        constexpr auto is_group_file() const -> bool {
            return (m_bits & GROUP_FILE_BIT) != 0;
        }

        [[nodiscard]]
        constexpr auto is_names_file() const -> bool {
            return (m_bits & NAMES_FILE_BIT) != 0;
        }

        [[nodiscard]]
        constexpr auto is_counts_file() const -> bool {
            return (m_bits & COUNTS_FILE_BIT) != 0;
        }

        [[nodiscard]]
        constexpr auto is_vmo_file() const -> bool {
            return is_names_file() || is_counts_file();
        }

      private:
        static constexpr auto GROUP_FILE_BIT = u64{1} << 32;
        static constexpr auto NAMES_FILE_BIT = u64{1} << 33;
        static constexpr auto COUNTS_FILE_BIT = u64{1} << 34;

        explicit constexpr Cookie(u64 const bits) : m_bits(bits) {}

        u64 m_bits;
    };
} // namespace

auto Handler::open_now(ustl::Option<u64> const directory, std::string_view const path,
                       Flags const flags) const -> ioservice::OpenResult {
    if ((flags & NOT_READING) != Flags::None) {
        return ustl::err(Status::AccessDenied);
    }

    auto const &index = m_counters.index();
    auto at = index.root().entry();
    if (directory.is_some()) {
        auto const cookie = Cookie::from_raw(*directory);
        if (cookie.is_group_file() || cookie.is_vmo_file()) {
            return ustl::err(Status::NotDir);
        }
        at = index.entry(cookie.node());
        // A file is not a place to walk from, not even to itself.
        if (at.as_group().is_none()) {
            return ustl::err(Status::NotDir);
        }
    }

    auto rest = path;
    while (!rest.empty()) {
        auto const slash = rest.find('/');
        auto const segment = rest.substr(0, slash);
        if (slash == std::string_view::npos) {
            rest = {};
        } else {
            rest = rest.substr(slash + 1);
        }
        if (segment.empty() || segment == ".") {
            continue;
        }
        // Only a group has anything below it.
        auto const group = at.as_group();
        if (group.is_none()) {
            return ustl::err(Status::NotDir);
        }
        if (segment == GROUP_FILE) {
            // A file has nothing below it.
            if (!rest.empty()) {
                return ustl::err(Status::NotDir);
            }
            return ustl::ok(ioservice::Opened{.kind = ioservice::ObjectKind::File,
                                              .cookie = Cookie::group_file_of(group->id()).raw()});
        }
        if (group->id() == index.root().id() && (segment == NAMES_FILE || segment == COUNTS_FILE)) {
            if (!rest.empty()) {
                return ustl::err(Status::NotDir);
            }
            auto const cookie =
                segment == NAMES_FILE ? Cookie::names_vmo_file() : Cookie::counts_vmo_file();
            return ustl::ok(
                ioservice::Opened{.kind = ioservice::ObjectKind::File, .cookie = cookie.raw()});
        }
        auto const next = group->child(segment);
        if (next.is_none()) {
            return ustl::err(Status::NotFound);
        }
        at = *next;
    }

    auto kind = ioservice::ObjectKind::File;
    if (at.as_group().is_some()) {
        kind = ioservice::ObjectKind::Directory;
    }
    return ustl::ok(ioservice::Opened{.kind = kind, .cookie = Cookie::of(at.id()).raw()});
}

auto Handler::open(u64 const, ustl::Option<u64> const directory, std::string_view const path,
                   Flags const flags, ioservice::Ticket const)
    -> ioservice::Answer<ioservice::OpenResult> {
    return ioservice::Done<ioservice::OpenResult>{open_now(directory, path, flags)};
}

auto Handler::read(u64 const, u64 const raw_cookie, u64 const offset, u64 const count,
                   ioservice::Ticket const) -> ioservice::Answer<ioservice::ReadResult> {
    auto const cookie = Cookie::from_raw(raw_cookie);
    if (cookie.is_vmo_file()) {
        return ioservice::Done<ioservice::ReadResult>{ustl::err(Status::NotSupported)};
    }
    auto const entry = m_counters.index().entry(cookie.node());
    auto const group = entry.as_group();
    auto const counter = entry.as_counter();
    if (!(cookie.is_group_file() && group.is_some()) && counter.is_none()) {
        return ioservice::Done<ioservice::ReadResult>{ustl::err(Status::NotFile)};
    }

    // Snapshot on offset == 0 or when switching cookies; chunked reads at offset > 0 for the same
    // cookie reuse m_text so values and line lengths stay consistent across a multi-read pass.
    auto const reuse_snapshot = m_has_snapshot && offset > 0 && m_snapshot_cookie == raw_cookie;
    auto text = std::string_view{};
    if (reuse_snapshot) {
        text = std::string_view{m_text.data(), m_snapshot_len};
    } else if (cookie.is_group_file() && group.is_some()) {
        text = m_counters.write_group_file(*group, m_text);
        m_snapshot_cookie = raw_cookie;
        m_snapshot_len = text.size();
        m_has_snapshot = true;
    } else {
        static_assert(counters::GROUP_TEXT_MAX >= counters::RENDERED_VALUE_MAX + 1);
        text = *m_counters.write_counter_file(*counter, m_text);
        m_snapshot_cookie = raw_cookie;
        m_snapshot_len = text.size();
        m_has_snapshot = true;
    }

    auto const size = text.size();
    auto const from = std::min<u64>(offset, size);
    auto const take = std::min<u64>(count, size - from);
    return ioservice::Done<ioservice::ReadResult>{
        ustl::ok(counters::bytes_of(text.substr(from, take)))};
}

auto Handler::read_dirents(u64 const, u64 const raw_cookie, u64 const cursor, u64 const max_bytes,
                           ioservice::Ticket const) -> ioservice::Answer<ioservice::EntriesResult> {
    auto const cookie = Cookie::from_raw(raw_cookie);
    if (cookie.is_group_file() || cookie.is_vmo_file()) {
        return ioservice::Done<ioservice::EntriesResult>{ustl::err(Status::NotDir)};
    }
    auto const group = m_counters.index().entry(cookie.node()).as_group();
    if (group.is_none()) {
        return ioservice::Done<ioservice::EntriesResult>{ustl::err(Status::NotDir)};
    }

    prot::io::DirentWriter writer(
        std::span<u8>{m_listing}.first(std::min<u64>(max_bytes, m_listing.size())));
    auto next = cursor;
    auto position = u64{0};
    auto full = false;
    auto list = [&](std::string_view const name, prot::io::DirentType const type) -> bool {
        auto const index = position;
        position += 1;
        if (index < cursor) {
            return true;
        }
        auto const status =
            writer.append({.ino = prot::io::INO_UNKNOWN, .type = type, .name = name});
        if (status != Status::Ok) {
            full = true;
            return false;
        }
        next = position;
        return true;
    };

    auto more = true;
    for (auto const child: group->children()) {
        auto type = prot::io::DirentType::File;
        if (child.as_group().is_some()) {
            type = prot::io::DirentType::Directory;
        }
        more = list(child.segment(), type);
        if (!more) {
            break;
        }
    }
    if (more) {
        more = list(GROUP_FILE, prot::io::DirentType::File);
    }
    if (more && group->id() == m_counters.index().root().id() && m_duplicate_vmo != nullptr) {
        if (m_names_vmo != ours::Uandle::Invalid) {
            more = list(NAMES_FILE, prot::io::DirentType::File);
        }
        if (more && m_counts_vmo != ours::Uandle::Invalid) {
            more = list(COUNTS_FILE, prot::io::DirentType::File);
        }
    }

    if (full && writer.written().empty()) {
        return ioservice::Done<ioservice::EntriesResult>{ustl::err(Status::BufferTooSmall)};
    }
    return ioservice::Done<ioservice::EntriesResult>{
        ustl::ok(ioservice::Entries{.dirents = writer.written(), .next = next})};
}

auto Handler::get_backing_memory(u64 const, u64 const raw_cookie, prot::io::VmoFlags const flags,
                                 ioservice::Ticket const)
    -> ioservice::Answer<ioservice::VmoResult> {
    auto const cookie = Cookie::from_raw(raw_cookie);
    if (!cookie.is_vmo_file() || m_duplicate_vmo == nullptr) {
        return ioservice::Done<ioservice::VmoResult>{ustl::err(Status::NotSupported)};
    }
    if ((flags & (prot::io::VmoFlags::Write | prot::io::VmoFlags::Execute)) !=
        prot::io::VmoFlags{}) {
        return ioservice::Done<ioservice::VmoResult>{ustl::err(Status::AccessDenied)};
    }
    auto const source = cookie.is_names_file() ? m_names_vmo : m_counts_vmo;
    if (source == ours::Uandle::Invalid) {
        return ioservice::Done<ioservice::VmoResult>{ustl::err(Status::NotSupported)};
    }
    return ioservice::Done<ioservice::VmoResult>{m_duplicate_vmo(source)};
}

auto Handler::clone(u64 const, u64 const cookie) -> ustl::Result<u64, Status> {
    return ustl::ok(cookie);
}

auto Handler::release(u64 const, u64 const cookie) -> void {
    if (m_has_snapshot && m_snapshot_cookie == cookie) {
        m_has_snapshot = false;
        m_snapshot_len = 0;
        m_snapshot_cookie = 0;
    }
}
} // namespace counters_service
