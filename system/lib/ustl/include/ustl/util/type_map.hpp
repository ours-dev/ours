/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef USTL_UTIL_TYPE_MAP_HPP
#define USTL_UTIL_TYPE_MAP_HPP 1

#include <ustl/util/type_list.hpp>

#include <array>
#include <type_traits>
#include <utility>

#include <cstddef>

namespace ustl {
template <typename Key, typename Value>
struct TypeMapEntry {
    using key_type = Key;
    using value_type = Value;
};

template <typename... Entries>
struct TypeMap {};

struct TypeAlgos {
    struct NotFound {};

  private:
    /// The positions of the types that |Predicate| does not drop.
    template <template <typename> class Predicate, typename... Types>
    static consteval auto kept_indices() {
        std::array<std::size_t, (std::size_t{!Predicate<Types>::value} + ... + 0)> kept{};
        std::size_t num_kept = 0;
        std::size_t index = 0;
        template for (constexpr bool IS_DROPPED: {bool{Predicate<Types>::value}...}) {
            if constexpr (!IS_DROPPED) {
                kept[num_kept++] = index;
            }
            ++index;
        }
        return kept;
    }

    template <template <typename> class Predicate, typename... Types>
    static consteval auto filter(TypeList<Types...>) {
        constexpr auto KEPT = kept_indices<Predicate, Types...>();
        constexpr auto [... INDEX] = std::make_index_sequence<KEPT.size()>{};
        return TypeList<Types...[KEPT[INDEX]]...>{};
    }

    template <typename Map, typename Key>
    struct FindImpl;

    template <typename... Keys, typename... Values, typename Key>
    struct FindImpl<TypeMap<TypeMapEntry<Keys, Values>...>, Key> {
        using type = TypeAt<first_true({std::is_same_v<Keys, Key>...}), Values..., NotFound>;
    };

  public:
    template <typename Map, typename Key>
    using Find = typename FindImpl<Map, Key>::type;

    /// Removes from |List| every type for which `Predicate<T>::value` is true,
    /// keeping the rest in order.
    ///
    /// Note the polarity: the predicate names what to discard, not what to
    /// keep. That reads naturally at the call sites, which pass filters such
    /// as `DisabledZoneFilter` -- "drop the zones that are disabled".
    template <typename List, template <typename> class Predicate>
    using Filter = decltype(filter<Predicate>(List{}));
};
} // namespace ustl

#endif // USTL_UTIL_TYPE_MAP_HPP
