/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>

#include <app/file.hpp>
#include <fsio/fsio.hpp>
#include <prot/io.hpp>

namespace app {
using ours::Status;
using ours::Uandle;

auto File::open(std::string_view const path, prot::io::Flags const flags)
    -> ustl::Result<File, Status> {
    auto const opened = fsio::open(path, flags | prot::io::Flags::ProtocolFile);
    if (opened.is_err()) {
        return ustl::err(opened.unwrap_err());
    }
    return ustl::ok(File{*opened});
}

File::~File() {
    if (m_handle != Uandle::Invalid) {
        auto _ = ours::uandle_close(m_handle);
    }
}

auto File::close() -> Status {
    return fsio::close(std::exchange(m_handle, Uandle::Invalid));
}

auto is_directory(std::string_view const path, std::span<u8> const page) -> bool {
    using prot::io::Flags;

    auto const directory = fsio::open(path, Flags::ProtocolDirectory | Flags::PermEnumerate);
    if (directory.is_err()) {
        return false;
    }
    auto const is_listed = fsio::read_dirents(*directory, page).is_ok();
    auto _ = ours::uandle_close(*directory);
    return is_listed;
}

auto read_all(Uandle const file, std::span<u8> const out) -> ustl::Result<usize, Status> {
    auto const read = read_block(file, out);
    if (read.is_err() || *read < out.size()) {
        return read;
    }
    // A full |out| does not say whether the file ended with it: one more byte does.
    auto beyond = std::array<u8, 1>{};
    auto const more = read_block(file, beyond);
    if (more.is_ok() && *more != 0) {
        return ustl::err(Status::BufferTooSmall);
    }
    if (more.is_err()) {
        return more;
    }
    return read;
}

auto read_block(Uandle const file, std::span<u8> const out) -> ustl::Result<usize, Status> {
    auto rest = out;
    for (;;) {
        auto const read = fsio::read(file, rest);
        if (read.is_err()) {
            return read;
        }
        rest = rest.subspan(*read);
        if (*read == 0 || rest.empty()) {
            return ustl::ok(out.size() - rest.size());
        }
    }
}

auto write_all(Uandle const file, std::span<u8 const> const bytes) -> Status {
    auto rest = bytes;
    while (!rest.empty()) {
        // fsio::write() refuses what one message cannot carry.
        auto const written =
            fsio::write(file, rest.first(std::min(rest.size(), prot::io::MAX_TRANSFER_SIZE)));
        if (written.is_err()) {
            return written.unwrap_err();
        }
        // Asking again would get the same answer.
        if (*written == 0) {
            return Status::NoSpace;
        }
        rest = rest.subspan(*written);
    }
    return Status::Ok;
}
} // namespace app
