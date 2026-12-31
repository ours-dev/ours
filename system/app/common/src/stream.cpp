/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <utility>

#include <app/stream.hpp>

namespace app {
using ours::Status;
using prot::io::Flags;

auto Input::read(std::span<u8> const memory) -> ustl::Result<std::span<u8 const>, Failure> {
    if (m_file.is_none()) {
        auto opened = File::open(m_path.view(), Flags::PermReadBytes);
        if (opened.is_err()) {
            return ustl::err(Failure::reading(m_path, ours::to_string(opened.unwrap_err())));
        }
        m_file = ustl::some(std::move(opened).unwrap());
    }
    auto const size = read_block(m_file->handle(), memory);
    if (size.is_err()) {
        return ustl::err(Failure::reading(m_path, ours::to_string(size.unwrap_err())));
    }
    m_size += *size;
    return ustl::ok(std::span<u8 const>{memory.first(*size)});
}

auto Output::open() -> ustl::Option<Failure> {
    if (m_file.is_some()) {
        return ustl::NONE;
    }
    auto opened = File::open(m_path.view(),
                             Flags::PermWriteBytes | Flags::FlagMaybeCreate | Flags::FileTruncate);
    if (opened.is_err()) {
        return failed(opened.unwrap_err());
    }
    m_file = ustl::some(std::move(opened).unwrap());
    return ustl::NONE;
}

auto Output::write(std::span<u8 const> const bytes) -> ustl::Option<Failure> {
    if (auto const failure = open(); failure.is_some()) {
        return failure;
    }
    if (auto const written = write_all(m_file->handle(), bytes); written != Status::Ok) {
        return failed(written);
    }
    m_size += bytes.size();
    return ustl::NONE;
}

auto Output::finish() -> ustl::Option<Failure> {
    if (auto const failure = open(); failure.is_some()) {
        return failure;
    }
    if (auto const closed = m_file->close(); closed != Status::Ok) {
        return failed(closed);
    }
    return ustl::NONE;
}

auto Output::failed(Status const status) const -> ustl::Option<Failure> {
    return ustl::some(Failure::writing(m_path, ours::to_string(status)));
}
} // namespace app
