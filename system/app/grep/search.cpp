/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "search.hpp"

#include <algorithm>

#include <app/file.hpp>
#include <app/text.hpp>
#include <ort/debug.hpp>
#include <prot/io.hpp>

namespace grep {
using ours::Status;
using prot::io::DirentType;
using prot::io::Flags;
using Show = Request::Show;

namespace {
    /// Whether a terminal shows |text| rather than obeying it.
    auto is_printable(std::string_view const text) -> bool {
        return std::ranges::none_of(text, [](char const character) {
            auto const byte = static_cast<u8>(character);
            return (byte < 0x20 && character != '\t' && character != '\r') || byte == 0x7F;
        });
    }
} // namespace

Search::Search(Request const &request, app::TreeWalk &walk, std::span<u8> const block)
    : m_request(request), m_walk(walk), m_block(block) {}

auto Search::run() -> Tally {
    for (auto const name: m_request.paths) {
        search_path(name);
    }
    return m_tally;
}

auto Search::search_path(std::string_view const name) -> void {
    auto const path = app::Path::parse(name);
    if (path.is_err()) {
        leave_out(name, path.unwrap_err());
        return;
    }
    if (!app::is_directory(path->view(), m_block)) {
        search_file(path->view());
    } else if (m_request.recursive) {
        search_tree(*path);
    } else {
        m_tally.has_failed = true;
        auto _ = ort::debug_line({"grep: ", path->view(), " is a directory, which takes -r"});
    }
}

auto Search::search_tree(app::Path const &root) -> void {
    m_walk.start(root);
    for (;;) {
        auto const next = m_walk.next();
        if (next.is_err()) {
            leave_out(next.unwrap_err().path, next.unwrap_err().status);
        } else if (next->is_none()) {
            return;
        } else if ((*next)->type != DirentType::Directory) {
            search_file((*next)->path);
        }
    }
}

auto Search::search_file(std::string_view const path) -> void {
    auto const file = app::File::open(path, Flags::PermReadBytes);
    if (file.is_err()) {
        leave_out(path, file.unwrap_err());
        return;
    }
    auto scanner = Scanner{m_request.pattern};
    auto lines = u64{0};
    auto binary_lines = u64{0};
    auto size = app::read_block(file->handle(), m_block);
    for (; size.is_ok(); size = app::read_block(file->handle(), m_block)) {
        scanner.feed(m_block.first(*size));
        for (auto line = scanner.next(); line.is_some(); line = scanner.next()) {
            lines += 1;
            if (m_request.show != Show::Lines) {
                continue;
            }
            if (is_printable(line->text)) {
                print(path, *line);
            } else {
                binary_lines += 1;
            }
        }
        if (*size == 0) {
            break;
        }
        m_tally.bytes += *size;
    }
    m_tally.lines += lines;
    if (binary_lines != 0) {
        auto _ = ort::debug_line(
            {"grep: ", path, ": binary lines, not shown: ", app::format_u64(binary_lines).view()});
    }
    if (size.is_err()) {
        leave_out(path, size.unwrap_err());
        return;
    }
    m_tally.files += 1;
    if (lines != 0) {
        m_tally.files_with_lines += 1;
    }
    if (m_request.show == Show::Counts) {
        auto const prefix = prefix_of(path);
        auto _ = ort::debug_line({prefix.path, prefix.colon, app::format_u64(lines).view()});
    }
}

auto Search::print(std::string_view const path, Scanner::Line const &line) const -> void {
    auto const prefix = prefix_of(path);
    auto number = app::Text<21>{};
    if (m_request.numbered) {
        number.append(app::format_u64(line.number).view());
        number.append(":");
    }
    auto const more = line.is_cut ? std::string_view{"..."} : std::string_view{};
    auto _ = ort::debug_line({prefix.path, prefix.colon, number.view(), line.text, more});
}

auto Search::leave_out(std::string_view const path, Status const status) -> void {
    m_tally.has_failed = true;
    auto _ = ort::debug_line({"grep: reading ", path, " failed: ", ours::to_string(status)});
}

auto Search::prefix_of(std::string_view const path) const -> Prefix {
    if (m_request.recursive || m_request.paths.size() > 1) {
        return {.path = path, .colon = ":"};
    }
    return {.path = {}, .colon = {}};
}
} // namespace grep
