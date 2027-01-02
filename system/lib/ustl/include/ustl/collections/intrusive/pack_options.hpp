/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_COLLECTIONS_INTRUSIVE_PACK_OPTIONS_HPP
#define USTL_COLLECTIONS_INTRUSIVE_PACK_OPTIONS_HPP 1

namespace ustl::collections::intrusive {
namespace detail {
    /// |Packed| with each of |Options| packed around it in turn.
    template <typename Packed, typename... Options>
    struct DoPack final {
        using Type = Packed;
    };

    template <typename Packed, typename First, typename... Remaining>
    struct DoPack<Packed, First, Remaining...> final {
        using Type = typename DoPack<typename First::template Pack<Packed>, Remaining...>::Type;
    };
} // namespace detail

/// The defaults with each option packed around them, so that a later option hides an earlier one.
template <typename DefaultOptions, typename... Options>
struct PackOptions final {
    using Type = typename detail::DoPack<DefaultOptions, Options...>::Type;
};
} // namespace ustl::collections::intrusive

#endif // USTL_COLLECTIONS_INTRUSIVE_PACK_OPTIONS_HPP
