/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <ustl/io/circular_buffer.hpp>

#include <memory>

#include <cassert>

namespace {
/// No default constructor; a copy shares |owners|, so its use count says how many exist.
struct Shared {
    explicit Shared(std::shared_ptr<int> owner) noexcept : owners(std::move(owner)) {}
    std::shared_ptr<int> owners;
};
} // namespace

auto main() -> int {
    auto const one = std::make_shared<int>(1);
    auto const two = std::make_shared<int>(2);
    ustl::io::CircularBuffer<Shared> ring;

    // No capacity yet: what is pushed is dropped.
    ring.push_back(Shared{one});
    assert(ring.empty() && one.use_count() == 1);

    assert(ring.resize(2).is_ok());
    ring.push_back(Shared{one});
    ring.push_back(Shared{one});
    assert(ring.full() && one.use_count() == 3);

    // Full: the oldest goes, and with it its share.
    ring.push_back(Shared{two});
    assert(ring.size() == 2U && one.use_count() == 2 && two.use_count() == 2);

    {
        auto const oldest = ring.pop_front();
        assert(oldest.is_some() && *oldest->owners == 1);
    }
    assert(one.use_count() == 1);

    // The oldest pushed again over itself.
    ring.push_back(Shared{one});
    ring.push_back(*ring.front());
    assert(ring.size() == 2U && *ring.back()->owners == 2 && one.use_count() == 2);

    ring.clear();
    assert(ring.empty() && one.use_count() == 1 && two.use_count() == 1);

    ring.push_back(Shared{two});
    {
        auto const other = std::move(ring);
        // NOLINTNEXTLINE(bugprone-use-after-move): the moved-from state is what is under test.
        assert(other.size() == 1U && ring.capacity() == 0U && two.use_count() == 2);
    }
    assert(two.use_count() == 1);
}
