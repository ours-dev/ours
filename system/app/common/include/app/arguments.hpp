/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_ARGUMENTS_HPP
#define APP_ARGUMENTS_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <ustl/option.hpp>

namespace app {
/// A program's arguments, taken one after another.
///
/// The value of an option comes right after its letter or is the next argument: "-j4" or "-j 4".
class Arguments final {
  public:
    /// The arguments |args|, the program's name not among them, which outlive this object.
    explicit Arguments(std::span<std::string_view const> const args) : m_rest(args) {}

    /// Takes the next argument.
    ///
    /// Returns:
    ///   - NONE: there are no more.
    [[nodiscard]]
    auto next() -> ustl::Option<std::string_view>;

    /// Takes the value of an option that |attached| comes right after: that, or when it is empty
    /// the next argument.
    ///
    /// Returns:
    ///   - NONE: there is neither.
    [[nodiscard]]
    auto value(std::string_view attached) -> ustl::Option<std::string_view>;

    /// Takes the value of an option as value() does, as a number from 1 to |most|.
    ///
    /// Returns:
    ///   - NONE: there is none, or it is anything else.
    [[nodiscard]]
    auto number(std::string_view attached, usize most) -> ustl::Option<usize>;

  private:
    std::span<std::string_view const> m_rest;
};
} // namespace app

#endif // #ifndef APP_ARGUMENTS_HPP
