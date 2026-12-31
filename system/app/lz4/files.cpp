/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "files.hpp"

#include <utility>

namespace lz4 {
using ours::Status;
using prot::io::Flags;

namespace {
    using Failure = Outcome::Failure;

    auto reading_failed(Status const status) -> Failure {
        return {.doing = Failure::Doing::Reading, .why = ours::to_string(status)};
    }

    auto writing_failed(Status const status) -> ustl::Option<Failure> {
        return ustl::some(
            Failure{.doing = Failure::Doing::Writing, .why = ours::to_string(status)});
    }
} // namespace

auto Input::read(std::span<u8> const memory) -> ustl::Result<std::span<u8 const>, Failure> {
    if (m_file.is_none()) {
        auto opened = app::File::open(m_path.view(), Flags::PermReadBytes);
        if (opened.is_err()) {
            return ustl::err(reading_failed(opened.unwrap_err()));
        }
        m_file = ustl::some(std::move(opened).unwrap());
    }
    auto const size = app::read_block(m_file->handle(), memory);
    if (size.is_err()) {
        return ustl::err(reading_failed(size.unwrap_err()));
    }
    m_size += *size;
    return ustl::ok(std::span<u8 const>{memory.first(*size)});
}

auto Output::open() -> ustl::Option<Failure> {
    if (m_file.is_some()) {
        return ustl::NONE;
    }
    auto opened = app::File::open(m_path.view(), Flags::PermWriteBytes | Flags::FlagMaybeCreate |
                                                     Flags::FileTruncate);
    if (opened.is_err()) {
        return writing_failed(opened.unwrap_err());
    }
    m_file = ustl::some(std::move(opened).unwrap());
    return ustl::NONE;
}

auto Output::write(std::span<u8 const> const bytes) -> ustl::Option<Failure> {
    if (auto const failure = open(); failure.is_some()) {
        return failure;
    }
    if (auto const written = app::write_all(m_file->handle(), bytes); written != Status::Ok) {
        return writing_failed(written);
    }
    m_size += bytes.size();
    return ustl::NONE;
}

auto Output::finish() -> ustl::Option<Failure> {
    if (auto const failure = open(); failure.is_some()) {
        return failure;
    }
    if (auto const closed = m_file->close(); closed != Status::Ok) {
        return writing_failed(closed);
    }
    return ustl::NONE;
}
} // namespace lz4
