/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>

#include <counters/client.hpp>
#include <fsio/fsio.hpp>
#include <prot/io.hpp>

namespace counters {
namespace {
    using ours::Status;
    using ours::Uandle;
    using prot::io::Flags;

    /// Closes the connection when the scope ends, whichever way it leaves.
    class Opened final {
      public:
        explicit Opened(Uandle const handle) : m_handle(handle) {}
        Opened(Opened const &) = delete;
        auto operator=(Opened const &) -> Opened & = delete;

        ~Opened() {
            // The connection may be gone already; the handle is closed either way.
            auto _ = fsio::close(m_handle);
        }

        [[nodiscard]]
        auto handle() const -> Uandle {
            return m_handle;
        }

      private:
        Uandle m_handle;
    };

    /// Reads |file| to its end into |text|; BufferTooSmall when there is more than it holds.
    auto read_all(Uandle const file, std::span<char> const text) -> ustl::Result<usize, Status> {
        auto filled = usize{0};
        while (true) {
            if (filled == text.size()) {
                // Full: there is nothing more only if the next Read finds the end.
                std::array<u8, 1> probe{};
                auto const read = fsio::read(file, probe);
                if (read.is_err()) {
                    return ustl::err(read.unwrap_err());
                }
                if (read.unwrap() != 0) {
                    return ustl::err(Status::BufferTooSmall);
                }
                return ustl::ok(filled);
            }
            auto const read = fsio::read(file, bytes_of(text.subspan(filled)));
            if (read.is_err()) {
                return ustl::err(read.unwrap_err());
            }
            if (read.unwrap() == 0) {
                return ustl::ok(filled);
            }
            filled += read.unwrap();
        }
    }
} // namespace

auto Client::value(std::string_view const name) const -> ustl::Result<i64, Status> {
    std::array<char, MAX_PATH_BYTES> path{};
    auto const where = counter_path(m_mount, name, path);
    if (where.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    // Demanding a file makes a group's name NotFile at the open, not a read of nothing.
    auto const opened = fsio::open(*where, Flags::ProtocolFile | Flags::PermReadBytes);
    if (opened.is_err()) {
        return ustl::err(opened.unwrap_err());
    }
    Opened const file(opened.unwrap());

    std::array<char, RENDERED_VALUE_MAX + 1> text{};
    auto const size = read_all(file.handle(), text);
    if (size.is_err()) {
        return ustl::err(size.unwrap_err());
    }
    auto const value = parse_counter_file({text.data(), size.unwrap()});
    if (value.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    return ustl::ok(*value);
}

auto Client::value(Counter const counter) const -> ustl::Result<i64, Status> {
    return value(info(counter).name);
}

auto Client::read_group(std::string_view const group, std::span<char> const buffer) const
    -> ustl::Result<GroupText, Status> {
    std::array<char, MAX_PATH_BYTES> path{};
    auto const where = group_path(m_mount, group, path);
    if (where.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    auto const opened = fsio::open(*where, Flags::ProtocolFile | Flags::PermReadBytes);
    if (opened.is_err()) {
        return ustl::err(opened.unwrap_err());
    }
    Opened const file(opened.unwrap());
    auto const size = read_all(file.handle(), buffer);
    if (size.is_err()) {
        return ustl::err(size.unwrap_err());
    }
    auto const text = GroupText::parse({buffer.data(), size.unwrap()});
    if (text.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    return ustl::ok(*text);
}

auto Client::complete(std::string_view const prefix, std::span<char> const buffer) const
    -> ustl::Result<Completions, Status> {
    auto made = Completions::of(prefix, buffer);
    if (made.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    auto &completions = *made;
    std::array<char, MAX_PATH_BYTES> path{};
    auto const where = directory_path(m_mount, completions.group(), path);
    if (where.is_none()) {
        return ustl::err(Status::InvArgs);
    }
    auto const opened =
        fsio::open(*where, Flags::ProtocolDirectory | Flags::PermEnumerate | Flags::PermReadBytes);
    if (opened.is_err()) {
        return ustl::err(opened.unwrap_err());
    }
    Opened const directory(opened.unwrap());

    std::array<u8, 1024> listing{};
    while (true) {
        auto const read = fsio::read_dirents(directory.handle(), listing);
        if (read.is_err()) {
            return ustl::err(read.unwrap_err());
        }
        if (read.unwrap() == 0) {
            return ustl::ok(completions);
        }
        prot::io::DirentReader reader(std::span{listing}.first(read.unwrap()));
        while (true) {
            auto const entry = reader.next();
            if (entry.is_err()) {
                return ustl::err(entry.unwrap_err());
            }
            if (entry.unwrap().is_none()) {
                break;
            }
            completions.offer(entry.unwrap()->name,
                              entry.unwrap()->type == prot::io::DirentType::Directory);
        }
    }
}
} // namespace counters
