/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "copy.hpp"

#include <ours/vdso.hpp>

#include <app/file.hpp>
#include <fsio/fsio.hpp>
#include <prot/io.hpp>

namespace cp {
using ours::Status;
using prot::io::DirentType;
using prot::io::Flags;
using Side = Copy::Failure::Side;

namespace {
    auto is_directory(app::Path const &path, std::span<u8> const page) -> bool {
        auto const opened =
            fsio::open(path.view(), Flags::ProtocolDirectory | Flags::PermEnumerate);
        if (opened.is_err()) {
            return false;
        }
        auto const listed = fsio::read_dirents(*opened, page).is_ok();
        auto _ = ours::uandle_close(*opened);
        return listed;
    }

    auto source_failed(std::string_view const path, Status const status)
        -> ustl::Option<Copy::Failure> {
        return ustl::some(Copy::Failure{.side = Side::Source, .path = path, .status = status});
    }
} // namespace

auto Plan::make(Request const &request, std::span<u8> const page)
    -> ustl::Result<Plan, std::string_view> {
    using Why = std::string_view;

    auto const is_tree = is_directory(request.source, page);
    if (is_tree && !request.recursive) {
        return ustl::err(Why{"the source is a directory, which takes -r"});
    }
    auto target = request.target;
    if (is_directory(target, page)) {
        auto const name = request.source.name();
        if (name.empty()) {
            return ustl::err(Why{"the source has no name to go into a directory under"});
        }
        if (target.push(name) != Status::Ok) {
            return ustl::err(Why{"the target's path is too long"});
        }
    }
    if (target.view() == request.source.view()) {
        return ustl::err(Why{"the source and the target are the same"});
    }
    if (is_tree && target.is_at_or_below(request.source)) {
        return ustl::err(Why{"a directory cannot be copied into itself"});
    }
    return ustl::ok(Plan{.source = request.source, .target = target, .is_tree = is_tree});
}

Copy::Copy(Plan const &plan, app::TreeWalk &walk, std::span<u8> const block)
    : m_plan(plan), m_target(plan.target), m_walk(walk), m_block(block) {}

auto Copy::run() -> ustl::Option<Failure> {
    auto failure = ustl::Option<Failure>{};
    if (m_step == Step::Begin) {
        failure = copy_root();
    }
    while (failure.is_none() && m_step == Step::Walk) {
        failure = copy_next();
    }
    return failure;
}

auto Copy::copy_root() -> ustl::Option<Failure> {
    if (!m_plan.is_tree) {
        m_step = Step::Done;
        return copy_file(m_plan.source.view());
    }
    m_step = Step::Walk;
    m_walk.start(m_plan.source);
    return make_directory();
}

auto Copy::copy_next() -> ustl::Option<Failure> {
    auto const next = m_walk.next();
    if (next.is_err()) {
        return source_failed(next.unwrap_err().path, next.unwrap_err().status);
    }
    if (next->is_none()) {
        m_step = Step::Done;
        return ustl::NONE;
    }
    auto const &entry = **next;
    m_target = m_plan.target;
    if (auto const status = m_target.push(entry.relative); status != Status::Ok) {
        return target_failed(status);
    }
    if (entry.type == DirentType::Directory) {
        return make_directory();
    }
    return copy_file(entry.path);
}

auto Copy::copy_file(std::string_view const source) -> ustl::Option<Failure> {
    auto const input = app::File::open(source, Flags::PermReadBytes);
    if (input.is_err()) {
        return source_failed(source, input.unwrap_err());
    }
    auto size = app::read_block(input->handle(), m_block);
    if (size.is_err()) {
        return source_failed(source, size.unwrap_err());
    }
    auto output = app::File::open(m_target.view(), Flags::PermWriteBytes | Flags::FlagMaybeCreate |
                                                       Flags::FileTruncate);
    if (output.is_err()) {
        return target_failed(output.unwrap_err());
    }
    while (*size != 0) {
        auto const written = app::write_all(output->handle(), m_block.first(*size));
        if (written != Status::Ok) {
            return target_failed(written);
        }
        m_tally.bytes += *size;
        size = app::read_block(input->handle(), m_block);
        if (size.is_err()) {
            return source_failed(source, size.unwrap_err());
        }
    }
    if (auto const closed = output->close(); closed != Status::Ok) {
        return target_failed(closed);
    }
    m_tally.files += 1;
    return ustl::NONE;
}

auto Copy::make_directory() -> ustl::Option<Failure> {
    auto const made =
        fsio::open(m_target.view(), Flags::ProtocolDirectory | Flags::FlagMaybeCreate);
    if (made.is_err()) {
        return target_failed(made.unwrap_err());
    }
    // The server's answer to the open arrives with the close.
    if (auto const status = fsio::close(*made); status != Status::Ok) {
        return target_failed(status);
    }
    m_tally.directories += 1;
    return ustl::NONE;
}

auto Copy::target_failed(Status const status) -> ustl::Option<Failure> {
    m_step = Step::Done;
    return ustl::some(Failure{.side = Side::Target, .path = m_target.view(), .status = status});
}
} // namespace cp
