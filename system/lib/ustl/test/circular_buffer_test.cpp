/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <ustl/io/circular_buffer.hpp>

#include <memory>
#include <utility>

#include <cassert>
#include <cstddef>

namespace {
using ustl::collections::Allocator;
using ustl::collections::Error;

/// No default constructor; a copy shares |owners|, so its use count says how many exist.
struct Shared {
    explicit Shared(std::shared_ptr<int> owner) noexcept : owners(std::move(owner)) {}
    std::shared_ptr<int> owners;
};

/// Move-only element with a const member to exercise rvalue push_back/emplace_back and std::launder.
struct MoveOnlyConst {
    int const id;
    std::unique_ptr<int> payload;

    MoveOnlyConst(int const value, int const data) noexcept
        : id(value), payload(std::make_unique<int>(data)) {}
    MoveOnlyConst(MoveOnlyConst const &) = delete;
    auto operator=(MoveOnlyConst const &) -> MoveOnlyConst & = delete;
    MoveOnlyConst(MoveOnlyConst &&other) noexcept = default;
    auto operator=(MoveOnlyConst &&other) -> MoveOnlyConst & = delete;
};

int LAST_HINT = 0;

template <typename T>
struct HintedAllocator {
    auto try_allocate(std::size_t const n, int const hint = 1) noexcept
        -> ustl::Result<T *, Error> {
        LAST_HINT = hint;
        return Allocator<T>{}.try_allocate(n);
    }
    auto deallocate(T *const pointer, std::size_t const n) noexcept -> void {
        Allocator<T>{}.deallocate(pointer, n);
    }
};
} // namespace

auto main() -> int {
    auto const one = std::make_shared<int>(1);
    auto const two = std::make_shared<int>(2);
    ustl::io::CircularBuffer<Shared> ring;

    // No capacity yet: what is pushed is dropped.
    ring.push_back(Shared{one});
    assert(ring.empty() && one.use_count() == 1);

    assert(ring.try_resize(2).is_ok());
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

    // Move-only elements with const members: push_back(&&), emplace_back, overwrite wrap-around.
    ustl::io::CircularBuffer<MoveOnlyConst, HintedAllocator<MoveOnlyConst>> move_ring;
    assert(move_ring.try_resize(2, 9).is_ok() && LAST_HINT == 9);
    move_ring.push_back(MoveOnlyConst{1, 100});
    move_ring.emplace_back(2, 200);
    assert(move_ring.full());
    assert(move_ring.front()->id == 1 && *move_ring.front()->payload == 100);
    assert(move_ring.back()->id == 2 && *move_ring.back()->payload == 200);

    // Overwrite oldest slot (const member replaced in place, accessed via std::launder).
    move_ring.emplace_back(3, 300);
    assert(move_ring.front()->id == 2 && move_ring.back()->id == 3);
    move_ring.push_back(MoveOnlyConst{4, 400});
    assert(move_ring.front()->id == 3 && move_ring.back()->id == 4);

    auto first = move_ring.pop_front();
    assert(first.is_some() && first->id == 3 && *first->payload == 300);
    auto second = move_ring.pop_front();
    assert(second.is_some() && second->id == 4 && *second->payload == 400);
    assert(move_ring.empty());
}
