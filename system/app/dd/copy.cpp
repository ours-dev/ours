/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "copy.hpp"

#include <ours/vdso.hpp>

#include <algorithm>
#include <utility>

#include <app/file.hpp>
#include <fsio/fsio.hpp>

namespace dd {
using ours::Status;
using ours::Uandle;
using prot::io::Flags;

namespace {
    using Side = Outcome::Side;

    /// A connection to a file, closed when it goes. Move-only.
    class File final {
      public:
        static auto open(app::Path const &path, Flags const flags) -> ustl::Result<File, Status> {
            auto const opened = fsio::open(path.view(), flags | Flags::ProtocolFile);
            if (opened.is_err()) {
                return ustl::err(opened.unwrap_err());
            }
            return ustl::ok(File{*opened});
        }

        File(File &&other) noexcept : m_handle(std::exchange(other.m_handle, Uandle::Invalid)) {}
        File(File const &) = delete;
        auto operator=(File const &) -> File & = delete;

        /// |other| closes what this one had.
        auto operator=(File &&other) noexcept -> File & {
            std::swap(m_handle, other.m_handle);
            return *this;
        }

        ~File() {
            if (m_handle != Uandle::Invalid) {
                auto _ = ours::uandle_close(m_handle);
            }
        }

        [[nodiscard]]
        auto handle() const -> Uandle {
            return m_handle;
        }

        /// Closes it now, and returns what the server says to that.
        auto close() -> Status {
            return fsio::close(std::exchange(m_handle, Uandle::Invalid));
        }

      private:
        explicit File(Uandle const handle) : m_handle(handle) {}

        Uandle m_handle;
    };
} // namespace

auto copy(Request const &request, std::span<u8> const block) -> Outcome {
    auto outcome = Outcome{};
    auto const fail = [&outcome](Side const side, Status const status) {
        outcome.failure = ustl::some(Outcome::Failure{.side = side, .status = status});
        return outcome;
    };

    auto input = ustl::Option<File>{};
    if (auto const *const path = std::get_if<app::Path>(&request.input); path != nullptr) {
        auto opened = File::open(*path, Flags::PermReadBytes);
        if (opened.is_err()) {
            return fail(Side::Input, opened.unwrap_err());
        }
        input = ustl::some(std::move(opened).unwrap());
    }
    auto const read_next = [&]() -> ustl::Result<usize, Status> {
        auto const left = request.limit - outcome.copied;
        auto const out = block.first(static_cast<usize>(std::min<u64>(block.size(), left)));
        if (input.is_some()) {
            return app::read_block(input->handle(), out);
        }
        ustl::get<Generator>(request.input).fill(outcome.copied, out);
        return ustl::ok(out.size());
    };
    auto size = read_next();
    if (size.is_err()) {
        return fail(Side::Input, size.unwrap_err());
    }

    auto output = ustl::Option<File>{};
    if (request.output.is_some()) {
        auto opened = File::open(*request.output, Flags::PermWriteBytes | Flags::FlagMaybeCreate |
                                                      Flags::FileTruncate);
        if (opened.is_err()) {
            return fail(Side::Output, opened.unwrap_err());
        }
        output = ustl::some(std::move(opened).unwrap());
    }
    while (*size != 0) {
        if (output.is_some()) {
            auto const written = app::write_all(output->handle(), block.first(*size));
            if (written != Status::Ok) {
                return fail(Side::Output, written);
            }
        }
        outcome.copied += *size;
        if (outcome.copied == request.limit) {
            break;
        }
        size = read_next();
        if (size.is_err()) {
            return fail(Side::Input, size.unwrap_err());
        }
    }
    if (output.is_some()) {
        if (auto const closed = output->close(); closed != Status::Ok) {
            return fail(Side::Output, closed);
        }
    }
    return outcome;
}
} // namespace dd
