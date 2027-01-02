/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Non-owning, trivially copyable two-pointer reference to any invocable callable. Fits in two
/// registers on x86-64 and imposes no capture-size limit, for synchronous callbacks across `.cpp`
/// or virtual boundaries. Never store a FunctionRef past the lifetime of the callable it borrows.
#ifndef USTL_FUNCTION_FUNCTION_REF_HPP
#define USTL_FUNCTION_FUNCTION_REF_HPP 1

#include <concepts>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#include <cstddef>

namespace ustl::function {

template <typename Sig>
class FunctionRef;

template <typename Ret, typename... Args>
class FunctionRef<Ret(Args...)> final {
  public:
    constexpr FunctionRef() noexcept = default;
    constexpr FunctionRef(std::nullptr_t) noexcept {}

    /// Borrows |fn| for synchronous invocation. Captures of any size and alignment are supported
    /// without copying or allocating.
    template <typename Fn>
        requires(!std::same_as<std::remove_cvref_t<Fn>, FunctionRef> &&
                 !std::same_as<std::remove_cvref_t<Fn>, std::nullptr_t> &&
                 !std::is_pointer_v<std::remove_cvref_t<Fn>> &&
                 std::is_invocable_r_v<Ret, Fn &, Args...>)
    FunctionRef(Fn &&fn [[clang::lifetimebound]]
                ) noexcept
        : m_obj(const_cast<void *>(static_cast<void const *>(std::addressof(fn))))
        , m_thunk([](void *const obj, Args... args) -> Ret {
            if constexpr (std::is_void_v<Ret>) {
                std::invoke(*static_cast<std::remove_reference_t<Fn> *>(obj),
                            std::forward<Args>(args)...);
            } else {
                return std::invoke(*static_cast<std::remove_reference_t<Fn> *>(obj),
                                   std::forward<Args>(args)...);
            }
        }) {}

    /// Binds a plain function pointer directly (a null pointer produces an empty FunctionRef).
    template <typename R, typename... A>
        requires(std::is_invocable_r_v<Ret, R (*)(A...), Args...>)
    FunctionRef(R (*fp)(A...)) noexcept {
        if (fp != nullptr) {
            m_obj = reinterpret_cast<void *>(fp);
            m_thunk = [](void *const obj, Args... args) -> Ret {
                auto *const fn = reinterpret_cast<R (*)(A...)>(obj);
                if constexpr (std::is_void_v<Ret>) {
                    fn(std::forward<Args>(args)...);
                } else {
                    return fn(std::forward<Args>(args)...);
                }
            };
        }
    }

    [[nodiscard]]
    explicit constexpr operator bool() const noexcept {
        return m_thunk != nullptr;
    }

    auto operator()(Args... args) const -> Ret {
        return m_thunk(m_obj, std::forward<Args>(args)...);
    }

  private:
    void *m_obj = nullptr;
    auto (*m_thunk)(void *, Args...) -> Ret = nullptr;
};

} // namespace ustl::function

#endif // USTL_FUNCTION_FUNCTION_REF_HPP
