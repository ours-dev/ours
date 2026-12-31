/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "sorted_lines.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <ranges>

#include <app/parallel.hpp>

namespace sort {
using ours::Status;

namespace {
    struct Range {
        usize begin;
        usize end;
    };

    /// |total| things in pieces of one size, but for the last: a task each. There are more than
    /// there can be threads, so that a thread that gets less of a CPU holds up few of them.
    class Pieces final {
      public:
        static constexpr auto MAX = 4 * app::MAX_WORKERS;

        /// As many pieces as there can be of at least |least| things.
        Pieces(usize const total, usize const least)
            : m_total(total), m_size(std::max(least, (total + MAX - 1) / MAX)) {}

        [[nodiscard]]
        auto count() const -> usize {
            return (m_total + m_size - 1) / m_size;
        }

        [[nodiscard]]
        auto size() const -> usize {
            return m_size;
        }

        auto operator[](usize const index) const -> Range {
            return {.begin = index * m_size, .end = std::min((index + 1) * m_size, m_total)};
        }

      private:
        usize m_total;
        usize m_size;
    };

    /// Two runs of lines, each in order.
    struct Runs {
        std::span<Line const> low;
        std::span<Line const> high;

        /// How many of |low| are among the first |count| lines of the two together.
        [[nodiscard]]
        auto low_among(usize const count, Order const &order) const -> usize {
            // With |taken| of |low|, the others are of |high|. That is too few when the next of
            // |low| goes before the last of those.
            auto const least = count - std::min(count, high.size());
            auto const most = std::min(count, low.size());
            return *std::ranges::partition_point(
                std::views::iota(least, most + 1), [&](usize const taken) {
                    return taken < most && order(low[taken], high[count - taken - 1]);
                });
        }

        /// Fills |out| with the lines from |begin| on of the two together, in order.
        auto merge_from(usize const begin, Order const &order, std::span<Line> const out) const
            -> void {
            auto const end = begin + out.size();
            auto const low_begin = low_among(begin, order);
            auto const low_end = low_among(end, order);
            std::ranges::merge(
                low.subspan(low_begin, low_end - low_begin),
                high.subspan(begin - low_begin, (end - low_end) - (begin - low_begin)), out.begin(),
                order);
        }
    };

    /// Sorts a text in three steps, each on all threads: finds the lines, sorts them piece by piece,
    /// and merges the pieces, twice as many each time.
    class Sorter final {
      public:
        Sorter(std::string_view const text, Order const &order, usize const threads,
               ours::Uandle const vma)
            : m_text(text)
            , m_order(order)
            , m_vma(vma)
            , m_most_threads(threads)
            , m_text_pieces(text.size(), MIN_TEXT) {}

        /// Counts the lines, which says how much memory they take.
        auto count() -> usize {
            run(m_text_pieces.count(), [this](usize const index) {
                m_first_lines[index] = count_in(m_text_pieces[index]);
            });
            auto const pieces = std::span{m_first_lines}.first(m_text_pieces.count());
            auto const total = std::reduce(pieces.begin(), pieces.end(), usize{0});
            std::exclusive_scan(pieces.begin(), pieces.end(), pieces.begin(), usize{0});
            return total;
        }

        /// Sorts the lines into |lines| or |spare|, and returns which. Both have room for all.
        auto sort(std::span<Line> const lines, std::span<Line> const spare) -> std::span<Line> {
            run(m_text_pieces.count(), [&](usize const index) {
                find_in(m_text_pieces[index], lines.subspan(m_first_lines[index]));
            });
            auto const pieces = Pieces{lines.size(), MIN_LINES};
            run(pieces.count(), [&](usize const index) {
                auto const [begin, end] = pieces[index];
                std::ranges::sort(lines.subspan(begin, end - begin), m_order);
            });
            auto from = lines;
            auto to = spare;
            for (auto run_size = pieces.size(); run_size < lines.size(); run_size *= 2) {
                run(pieces.count(),
                    [&](usize const index) { merge_in(pieces[index], run_size, from, to); });
                std::swap(from, to);
            }
            return from;
        }

        /// The most threads that worked at once.
        [[nodiscard]]
        auto threads() const -> usize {
            return m_threads;
        }

      private:
        /// The least one task gets: with less, starting a thread takes longer than the work.
        static constexpr auto MIN_TEXT = usize{64} << 10;
        static constexpr auto MIN_LINES = usize{1024};

        auto run(usize const tasks, std::invocable<usize> auto const &work) -> void {
            auto const threads = app::parallel_for(m_vma, tasks, m_most_threads,
                                                   [&](usize const task, usize) { work(task); });
            m_threads = std::max(m_threads, threads);
        }

        /// How many lines begin in |piece| of the text: at the text's begin, and after each '\n'.
        [[nodiscard]]
        auto count_in(Range const piece) const -> usize {
            auto const is_first = piece.begin == 0;
            auto const before = is_first ? usize{0} : piece.begin - 1;
            auto const ends = m_text.substr(before, piece.end - 1 - before);
            return usize{is_first} + static_cast<usize>(std::ranges::count(ends, '\n'));
        }

        /// Puts the lines that begin in |piece| of the text into |out|.
        auto find_in(Range const piece, std::span<Line> const out) const -> void {
            auto at = piece.begin;
            if (at != 0) {
                // A line that comes in from the piece before is that one's.
                at = end_of_line(at - 1) + 1;
            }
            for (auto to = out.begin(); at < piece.end; ++to) {
                auto const end = end_of_line(at);
                *to = m_order.line_at(at, end - at);
                at = end + 1;
            }
        }

        /// Where the first '\n' at |at| or after it is, or the text's end.
        [[nodiscard]]
        auto end_of_line(usize const at) const -> usize {
            return std::min(m_text.find('\n', at), m_text.size());
        }

        /// Fills |piece| of |to| with the lines that belong there once each two runs of |run_size|
        /// lines in |from| are one. A piece is never in more than one such two.
        auto merge_in(Range const piece, usize const run_size, std::span<Line const> const from,
                      std::span<Line> const to) const -> void {
            auto const begin = piece.begin - piece.begin % (2 * run_size);
            auto const both = from.subspan(begin, std::min(2 * run_size, from.size() - begin));
            auto const low_size = std::min(run_size, both.size());
            Runs{.low = both.first(low_size), .high = both.subspan(low_size)}.merge_from(
                piece.begin - begin, m_order, to.subspan(piece.begin, piece.end - piece.begin));
        }

        std::string_view m_text;
        Order const &m_order;
        ours::Uandle m_vma;
        usize m_most_threads;
        usize m_threads = 1;
        Pieces m_text_pieces;
        /// For each piece of the text, how many lines begin before it.
        std::array<usize, Pieces::MAX> m_first_lines{};
    };
} // namespace

auto SortedLines::create(std::string_view const text, Order const &order, usize const threads,
                         ours::Uandle const vma) -> ustl::Result<SortedLines, Status> {
    auto sorter = Sorter{text, order, threads, vma};
    auto const count = sorter.count();
    // A buffer has at least a byte.
    auto memory = app::MappedBuffer::create(vma, std::max(2 * count * sizeof(Line), usize{1}));
    if (memory.is_err()) {
        return ustl::err(memory.unwrap_err());
    }
    auto *const lines = reinterpret_cast<Line *>(memory->bytes().data());
    auto sorted = sorter.sort({lines, count}, {lines + count, count});
    if (order.rules().unique) {
        auto const again = std::ranges::unique(
            sorted, [&](Line const &lhs, Line const &rhs) { return order.are_same(lhs, rhs); });
        sorted = sorted.first(sorted.size() - again.size());
    }
    return ustl::ok(SortedLines{std::move(memory).unwrap(), sorted, count, sorter.threads()});
}
} // namespace sort
