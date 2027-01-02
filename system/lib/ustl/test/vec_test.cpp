/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Vec: which elements exist. Each step of a test says how many were constructed and destroyed by
// it, so an element kept past its removal, or one made before it was added, shows.

#include <ustl/collections/vec.hpp>

#include <limits>
#include <utility>

#include <cassert>
#include <cstddef>
#include <cstdint>

namespace {
using ustl::collections::Allocator;
using ustl::collections::Error;
using ustl::collections::Vec;

/// What happened to every Tracked since the last take().
struct Events {
    int made = 0;      ///< constructed from a number
    int defaulted = 0; ///< constructed from nothing
    int moved = 0;     ///< move constructed
    int destroyed = 0;

    auto operator==(Events const &) const -> bool = default;
};
Events EVENTS;
int LIVE = 0;

auto take() -> Events {
    return std::exchange(EVENTS, {});
}

/// Move-only, with no default constructor.
class Tracked {
  public:
    explicit Tracked(int const value) noexcept : m_value(value) {
        ++EVENTS.made;
        ++LIVE;
    }
    Tracked(Tracked &&other) noexcept : m_value(std::exchange(other.m_value, -1)) {
        ++EVENTS.moved;
        ++LIVE;
    }
    auto operator=(Tracked &&other) noexcept -> Tracked & {
        assert(this != &other);
        m_value = std::exchange(other.m_value, -1);
        return *this;
    }
    ~Tracked() {
        ++EVENTS.destroyed;
        --LIVE;
    }

    [[nodiscard]]
    auto value() const -> int {
        return m_value;
    }

  protected:
    struct FromNothing {};
    explicit Tracked(FromNothing) noexcept : m_value(0) {
        ++EVENTS.defaulted;
        ++LIVE;
    }

  private:
    int m_value;
};

class DefaultTracked final: public Tracked {
  public:
    using Tracked::Tracked;
    DefaultTracked() noexcept : Tracked(FromNothing{}) {}
};

/// The values of |vec| are |expected|, in that order.
template <typename V, typename... Ints>
auto holds(V const &vec, Ints const... expected) -> bool {
    int const wanted[] = {expected..., 0};
    if (vec.size() != sizeof...(expected)) {
        return false;
    }
    for (std::size_t i = 0; i < vec.size(); ++i) {
        if (vec[i].value() != wanted[i]) {
            return false;
        }
    }
    return true;
}

auto storage_alone_makes_no_element() -> void {
    Vec<Tracked> vec;
    assert(vec.try_reserve(8).is_ok());
    assert(vec.capacity() == 8U && vec.empty());
    assert(take() == Events{});

    assert(vec.try_reserve(3).is_ok());
    assert(vec.capacity() == 8U);
}

auto each_element_is_made_once_and_destroyed_when_removed() -> void {
    Vec<Tracked> vec;
    assert(vec.try_reserve(4).is_ok());
    for (auto value = 1; value <= 4; ++value) {
        assert(vec.try_emplace_back(value).unwrap()->value() == value);
    }
    assert((take() == Events{.made = 4}));

    vec.pop_back();
    assert((take() == Events{.destroyed = 1}));
    assert(holds(vec, 1, 2, 3));

    vec.clear();
    assert((take() == Events{.destroyed = 3}));
    assert(vec.empty() && vec.capacity() == 4U);

    vec.pop_back();
    assert(take() == Events{});
}

auto growing_moves_each_element_once() -> void {
    Vec<Tracked> vec;
    for (auto value = 1; value <= 4; ++value) {
        assert(vec.try_emplace_back(value).is_ok());
    }
    assert(vec.capacity() == 4U);
    take();

    assert(vec.try_emplace_back(5).is_ok());
    assert((take() == Events{.made = 1, .moved = 4, .destroyed = 4}));
    assert(holds(vec, 1, 2, 3, 4, 5));

    assert(vec.try_reserve(20).is_ok());
    assert((take() == Events{.moved = 5, .destroyed = 5}));
    assert(holds(vec, 1, 2, 3, 4, 5));
}

auto resizing_constructs_and_destroys_the_difference() -> void {
    Vec<DefaultTracked> vec;
    assert(vec.try_resize(5).is_ok());
    assert((take() == Events{.defaulted = 5}));
    assert(vec.capacity() == 5U);

    assert(vec.try_resize(2).is_ok());
    assert((take() == Events{.destroyed = 3}));

    // Back within the capacity: new elements, not the ones cut off.
    assert(vec.try_resize(4).is_ok());
    assert((take() == Events{.defaulted = 2}));
    assert(holds(vec, 0, 0, 0, 0));
}

auto erasing_destroys_as_many_as_it_removes() -> void {
    Vec<Tracked> vec;
    for (auto value = 1; value <= 6; ++value) {
        assert(vec.try_emplace_back(value).is_ok());
    }
    take();

    auto *const after_one = vec.erase(vec.begin() + 1);
    assert(after_one == vec.begin() + 1 && after_one->value() == 3);
    assert((take() == Events{.destroyed = 1}));
    assert(holds(vec, 1, 3, 4, 5, 6));

    auto *const after_range = vec.erase(vec.begin(), vec.begin() + 2);
    assert(after_range == vec.begin());
    assert((take() == Events{.destroyed = 2}));
    assert(holds(vec, 4, 5, 6));

    assert(vec.erase(vec.end() - 1) == vec.end());
    assert(holds(vec, 4, 5));
    assert(vec.erase(vec.begin(), vec.begin()) == vec.begin());
    assert(holds(vec, 4, 5));
}

auto inserting_keeps_the_order() -> void {
    Vec<Tracked> vec;
    assert(vec.try_insert(0, Tracked{2}).unwrap()->value() == 2);
    assert(vec.try_insert(0, Tracked{1}).is_ok());
    assert(vec.try_insert(2, Tracked{4}).is_ok());
    assert(vec.try_insert(2, Tracked{3}).unwrap() == vec.begin() + 2);
    assert(vec.try_insert(0, Tracked{0}).is_ok());
    assert(holds(vec, 0, 1, 2, 3, 4));

    // Out-of-bounds index is rejected without consuming the caller's value.
    auto untouched = Tracked{99};
    assert(vec.try_insert(vec.size() + 1U, std::move(untouched)).unwrap_err() == Error::InvArgs);
    // NOLINTNEXTLINE(bugprone-use-after-move): verifying it was not moved from on error.
    assert(untouched.value() == 99);
    assert(holds(vec, 0, 1, 2, 3, 4));
}

auto an_element_may_be_added_from_the_vector_itself() -> void {
    Vec<int> vec;
    for (auto value = 1; value <= 4; ++value) {
        assert(vec.try_push_back(value).is_ok());
    }
    assert(vec.size() == vec.capacity());
    assert(vec.try_push_back(vec[0]).is_ok());
    assert(vec[4] == 1);

    // Self-referential lvalue try_insert across growth.
    assert(vec.try_reserve(5).is_ok());
    while (vec.size() < vec.capacity()) {
        assert(vec.try_push_back(0).is_ok());
    }
    assert(vec.try_insert(0, vec[0]).is_ok());
    assert(vec[0] == 1);
}

auto moving_a_vector_moves_no_element() -> void {
    Vec<Tracked> vec;
    assert(vec.try_emplace_back(1).is_ok() && vec.try_emplace_back(2).is_ok());
    take();

    auto other = std::move(vec);
    assert(take() == Events{});
    // NOLINTNEXTLINE(bugprone-use-after-move): the moved-from state is what is under test.
    assert(vec.empty() && vec.capacity() == 0U && vec.data() == nullptr);
    assert(holds(other, 1, 2));

    Vec<Tracked> third;
    assert(third.try_emplace_back(9).is_ok());
    take();
    third = std::move(other);
    assert((take() == Events{.destroyed = 1}));
    assert(holds(third, 1, 2));
}

auto an_over_aligned_element_is_aligned() -> void {
    struct alignas(256) Wide {
        std::byte bytes[256];
    };
    Vec<Wide> vec;
    for (auto i = 0; i < 9; ++i) {
        auto *const wide = vec.try_emplace_back().unwrap();
        assert(reinterpret_cast<std::uintptr_t>(wide) % alignof(Wide) == 0U);
    }
}

/// Gives out |left| more allocations.
class ScarceResource final: public ustl::collections::MemoryResource {
  public:
    explicit ScarceResource(int const left) noexcept : m_left(left) {}

  protected:
    auto do_try_allocate(std::size_t const bytes, std::size_t const alignment) noexcept
        -> ustl::Result<void *, Error> override {
        if (m_left == 0) {
            return ustl::err(Error::OutOfMemory);
        }
        --m_left;
        return ustl::collections::new_delete_resource()->try_allocate(bytes, alignment);
    }
    auto do_deallocate(void *const pointer, std::size_t const bytes,
                       std::size_t const alignment) noexcept -> void override {
        ustl::collections::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }

  private:
    int m_left;
};

auto running_out_of_memory_changes_nothing() -> void {
    ScarceResource resource{1};
    Vec<Tracked> vec{Allocator<Tracked>{resource}};
    for (auto value = 1; value <= 4; ++value) {
        assert(vec.try_emplace_back(value).is_ok());
    }
    take();

    assert(vec.try_emplace_back(5).unwrap_err() == Error::OutOfMemory);
    assert(vec.try_reserve(5).unwrap_err() == Error::OutOfMemory);
    assert(vec.try_reserve(std::numeric_limits<std::size_t>::max()).unwrap_err() ==
           Error::CapacityOverflow);
    assert(take() == Events{});
    assert(holds(vec, 1, 2, 3, 4) && vec.capacity() == 4U);

    // What was to be added stays the caller's.
    auto kept = Tracked{6};
    assert(vec.try_push_back(std::move(kept)).is_err());
    // NOLINTNEXTLINE(bugprone-use-after-move): that it was not moved from is what is under test.
    assert(kept.value() == 6);

    // try_insert must also preserve a move-only value on OOM.
    assert(vec.try_insert(1, std::move(kept)).unwrap_err() == Error::OutOfMemory);
    // NOLINTNEXTLINE(bugprone-use-after-move): verifying it was not moved from on OOM.
    assert(kept.value() == 6);
    assert(holds(vec, 1, 2, 3, 4));
}

int LAST_HINT = 0;

/// An allocator with a hint of its own, which remembers the last in LAST_HINT.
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

auto a_hint_reaches_the_allocator() -> void {
    Vec<int, HintedAllocator<int>> vec;
    static_assert(sizeof(vec) == 3 * sizeof(void *), "an allocator with no state takes no room");

    assert(vec.try_push_back(1).is_ok() && LAST_HINT == 1);
    assert(vec.try_reserve(8, 2).is_ok() && LAST_HINT == 2);
    assert(vec.try_resize(9, 3).is_ok() && LAST_HINT == 3);
    assert(vec.size() == vec.capacity());
    assert(vec.try_push_back(1, 4).is_ok() && LAST_HINT == 4);

    // Grow via try_emplace_back_with with a custom hint.
    while (vec.size() < vec.capacity()) {
        assert(vec.try_push_back(0).is_ok());
    }
    assert(vec.try_emplace_back_with(7, 42).unwrap() == &vec[vec.size() - 1U]);
    assert(LAST_HINT == 7 && vec[vec.size() - 1U] == 42);
}

/// Allocator capped at |Limit| elements, exercising next_capacity() clamping and overflow rejection.
template <typename T, std::size_t Limit>
struct CappedAllocator {
    static constexpr auto max_size() noexcept -> std::size_t {
        return Limit;
    }
    auto try_allocate(std::size_t const n) noexcept -> ustl::Result<T *, Error> {
        assert(n <= Limit);
        return Allocator<T>{}.try_allocate(n);
    }
    auto deallocate(T *const pointer, std::size_t const n) noexcept -> void {
        Allocator<T>{}.deallocate(pointer, n);
    }
};

auto next_capacity_caps_and_rejects_overflow() -> void {
    // Limit = 5: initial capacity is 4, next growth must clamp to 5 (not double to 8), and a 6th
    // element must fail with CapacityOverflow.
    Vec<int, CappedAllocator<int, 5>> vec;
    for (auto i = 0; i < 4; ++i) {
        assert(vec.try_push_back(i).is_ok());
    }
    assert(vec.capacity() == 4U);
    assert(vec.try_push_back(4).is_ok());
    assert(vec.capacity() == 5U && vec.size() == 5U);
    assert(vec.try_push_back(5).unwrap_err() == Error::CapacityOverflow);
    assert(vec.try_reserve(6).unwrap_err() == Error::CapacityOverflow);
    assert(vec.size() == 5U && vec[4] == 4);
}

/// Element with const and reference members to exercise std::launder across slot reuse.
struct ConstAndRef {
    int const id;
    int &target;

    ConstAndRef(int const value, int &ref) noexcept : id(value), target(ref) {}
    ConstAndRef(ConstAndRef &&other) noexcept : id(other.id), target(other.target) {}
};

auto const_member_reuse_observes_new_object() -> void {
    int a = 10;
    int b = 20;
    Vec<ConstAndRef> vec;
    assert(vec.try_reserve(2).is_ok());
    assert(vec.try_emplace_back(1, a).is_ok());
    assert(vec[0].id == 1 && &vec[0].target == &a);

    vec.pop_back();
    assert(vec.try_emplace_back(2, b).is_ok());
    assert(vec[0].id == 2 && &vec[0].target == &b);
    assert(vec.front().value().id == 2);
    assert(vec.back().value().id == 2);
    assert(vec.data()->id == 2);

    // Grow so relocate_to moves laundered elements into fresh storage.
    assert(vec.try_emplace_back(3, a).is_ok());
    assert(vec.try_emplace_back(4, b).is_ok());
    assert(vec[0].id == 2 && vec[1].id == 3 && vec[2].id == 4);
}

/// Runs |test| with nothing counted, and checks that it left no element behind.
auto run(void (*const test)()) -> void {
    EVENTS = {};
    test();
    assert(LIVE == 0);
}
} // namespace

auto main() -> int {
    run(storage_alone_makes_no_element);
    run(each_element_is_made_once_and_destroyed_when_removed);
    run(growing_moves_each_element_once);
    run(resizing_constructs_and_destroys_the_difference);
    run(erasing_destroys_as_many_as_it_removes);
    run(inserting_keeps_the_order);
    run(an_element_may_be_added_from_the_vector_itself);
    run(moving_a_vector_moves_no_element);
    run(an_over_aligned_element_is_aligned);
    run(running_out_of_memory_changes_nothing);
    run(a_hint_reaches_the_allocator);
    run(next_capacity_caps_and_rejects_overflow);
    run(const_member_reuse_observes_new_object);
}
