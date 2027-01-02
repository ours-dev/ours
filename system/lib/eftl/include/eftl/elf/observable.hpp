/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EFTL_ELF_OBSERVABLE_HPP
#define EFTL_ELF_OBSERVABLE_HPP 1

#include <eftl/elf/config.hpp>
#include <eftl/elf/traits.hpp>

#include <type_traits>

namespace eftl::elf {
struct EflTraits32;
struct EflTraits64;

/// A base that lets a record make the observer that fills it in, without naming the ELF class again:
/// `info.make_observer<DynStrObserver>()` is `DynStrObserver<Traits>{info}`.
template <typename Traits>
struct Observable {
    static_assert(std::is_same_v<Traits, Traits32> || std::is_same_v<Traits, Traits64>,
                  "Unknown elf traits type");

    template <template <typename TraitsT> typename Observer>
    [[nodiscard]]
    constexpr auto make_observer(this auto &self) -> Observer<Traits> {
        return {self};
    }
};

} // namespace eftl::elf

#endif // EFTL_ELF_OBSERVABLE_HPP
