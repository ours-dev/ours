/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
/// Host test for ustl::util::Key (ustl/util/passkey.hpp).

#include <ustl/util/passkey.hpp>

#include <type_traits>

#include <cassert>

namespace {
using ustl::util::Key;

class OwnerA;
class OwnerB;
class Outsider;

static_assert(!std::is_default_constructible_v<Key<OwnerA>>);
static_assert(!std::is_aggregate_v<Key<OwnerA>>);
static_assert(!std::is_default_constructible_v<Key<OwnerA, OwnerB>>);

class Target {
  public:
    auto restricted(Key<OwnerA, OwnerB>, int const v) -> void {
        m_value = v;
    }

    [[nodiscard]]
    auto value() const -> int {
        return m_value;
    }

  private:
    int m_value = 0;
};

class OwnerA {
  public:
    static auto set(Target &target, int const v) -> void {
        target.restricted({}, v);
    }
};

class OwnerB {
  public:
    static auto set(Target &target, int const v) -> void {
        target.restricted({}, v);
    }
};

template <typename K>
concept CanFormKeyForTarget = requires(Target &target) { target.restricted(K{}, 0); };
static_assert(!CanFormKeyForTarget<Key<OwnerA, OwnerB>>);

} // namespace

auto main() -> int {
    Target target;
    OwnerA::set(target, 7);
    assert(target.value() == 7);
    OwnerB::set(target, 42);
    assert(target.value() == 42);
    return 0;
}
