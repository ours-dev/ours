/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef USTL_COLLECTIONS_VEC_HPP
#define USTL_COLLECTIONS_VEC_HPP 1

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/error.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

#include <algorithm>
#include <concepts>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <cstddef>

namespace ustl::collections {
/// A growable array over an allocator, the heap-backed counterpart to StaticVec.
///
/// Exactly the elements [0, size()) exist. The storage past them is raw: an element is constructed
/// when it is added and destroyed when it is removed, not when the vector next reallocates or dies.
/// So |T| needs no default constructor, and a Box or an Arc taken off the end lets go at once.
///
/// What can run out of memory begins with `try_` and answers a Result; on an error the vector is as
/// it was. Those that take |hints| hand them to the allocator, such as the allocation flags of a
/// kernel vector.
template <typename T, AllocatorFor<T> A = Allocator<T>>
class Vec final {
    static_assert(std::is_object_v<T>, "Vec values must be object types.");
    static_assert(std::is_nothrow_destructible_v<T>, "Vec values must be nothrow destructible.");
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "Vec values must be nothrow move constructible: growing moves them.");

  public:
    using value_type = T;
    using allocator_type = A;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = value_type &;
    using const_reference = value_type const &;
    using pointer = value_type *;
    using const_pointer = value_type const *;
    using iterator = pointer;
    using const_iterator = const_pointer;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    constexpr Vec() noexcept = default;

    constexpr explicit Vec(allocator_type allocator) noexcept : m_allocator(std::move(allocator)) {}

    Vec(Vec const &) = delete;
    auto operator=(Vec const &) -> Vec & = delete;

    Vec(Vec &&other) noexcept
        : m_allocator(other.m_allocator)
        , m_data(std::exchange(other.m_data, nullptr))
        , m_size(std::exchange(other.m_size, 0U))
        , m_capacity(std::exchange(other.m_capacity, 0U)) {}

    auto operator=(Vec &&other) noexcept -> Vec & {
        if (this != std::addressof(other)) {
            release();
            m_allocator = other.m_allocator;
            m_data = std::exchange(other.m_data, nullptr);
            m_size = std::exchange(other.m_size, 0U);
            m_capacity = std::exchange(other.m_capacity, 0U);
        }
        return *this;
    }

    ~Vec() noexcept {
        release();
    }

    [[nodiscard]]
    auto empty() const noexcept -> bool {
        return m_size == 0U;
    }

    [[nodiscard]]
    auto size() const noexcept -> size_type {
        return m_size;
    }

    [[nodiscard]]
    auto capacity() const noexcept -> size_type {
        return m_capacity;
    }

    [[nodiscard]]
    auto data() noexcept -> pointer {
        return empty() ? m_data : std::launder(m_data);
    }

    [[nodiscard]]
    auto data() const noexcept -> const_pointer {
        return empty() ? m_data : std::launder(m_data);
    }

    auto begin() noexcept -> iterator {
        return data();
    }
    auto end() noexcept -> iterator {
        return data() + m_size;
    }
    auto begin() const noexcept -> const_iterator {
        return data();
    }
    auto end() const noexcept -> const_iterator {
        return data() + m_size;
    }

    auto operator[](size_type index) noexcept -> reference {
        return *slot(index);
    }

    auto operator[](size_type index) const noexcept -> const_reference {
        return *slot(index);
    }

    [[nodiscard]]
    auto front() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(*slot(0U));
    }

    [[nodiscard]]
    auto back() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(*slot(m_size - 1U));
    }

    /// Makes room for |n| elements in all, allocating exactly that if there is less.
    ///
    /// Returns:
    /// - Ok: capacity() is at least |n|
    /// - CapacityOverflow when |n| exceeds what this vector's allocator can address
    /// - the allocator's Error
    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...>
    [[nodiscard]]
    auto try_reserve(size_type const n, Hints const... hints) noexcept -> Result<void, Error> {
        if (n <= m_capacity) {
            return ok();
        }
        if (n > max_capacity()) {
            return err(Error::CapacityOverflow);
        }

        auto fresh = m_allocator.try_allocate(n, hints...);
        if (fresh.is_err()) {
            return err(fresh.unwrap_err());
        }
        relocate_to(fresh.unwrap(), n);
        return ok();
    }

    /// Makes the vector |n| elements long, value-initializing those it adds and destroying those it
    /// cuts off.
    ///
    /// Returns:
    /// - Ok: size() is |n|
    /// - the allocator's Error
    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...> && std::is_default_constructible_v<T>
    [[nodiscard]]
    auto try_resize(size_type const n, Hints const... hints) noexcept -> Result<void, Error> {
        if (n <= m_size) {
            truncate(n);
            return ok();
        }

        if (auto reserved = try_reserve(n, hints...); reserved.is_err()) {
            return reserved;
        }
        std::uninitialized_value_construct_n(m_data + m_size, n - m_size);
        m_size = n;
        return ok();
    }

    /// Constructs an element at the end, from |args|, which may refer to an element of this vector.
    ///
    /// Returns:
    /// - the element; a pointer, because Result holds no reference
    /// - the allocator's Error
    template <typename... Args>
        requires std::is_constructible_v<T, Args &&...>
    auto try_emplace_back(Args &&...args) noexcept -> Result<pointer, Error> {
        return emplace_into(room_for_one(), std::forward<Args>(args)...);
    }

    /// Constructs an element at the end from |args|, passing |hint| to the allocator when growing.
    ///
    /// Behavior: |args| may refer to an element of this vector.
    ///
    /// Returns:
    /// - the element; a pointer, because Result holds no reference
    /// - the allocator's Error
    template <typename Hint, typename... Args>
        requires AllocatorFor<A, T, Hint> && std::is_constructible_v<T, Args &&...>
    auto try_emplace_back_with(Hint const hint, Args &&...args) noexcept -> Result<pointer, Error> {
        return emplace_into(room_for_one(hint), std::forward<Args>(args)...);
    }

    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...> && std::is_copy_constructible_v<T>
    auto try_push_back(value_type const &value, Hints const... hints) noexcept
        -> Result<pointer, Error> {
        return emplace_into(room_for_one(hints...), value);
    }

    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...>
    auto try_push_back(value_type &&value, Hints const... hints) noexcept
        -> Result<pointer, Error> {
        return emplace_into(room_for_one(hints...), std::move(value));
    }

    /// Puts |value| before the element at |index|; at size(), this is try_push_back().
    ///
    /// Returns:
    /// - the element
    /// - InvArgs when |index| exceeds size()
    /// - the allocator's Error, leaving |value| untouched
    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...> && std::is_copy_constructible_v<T> &&
                 std::is_nothrow_move_assignable_v<T>
    auto try_insert(size_type const index, value_type const &value, Hints const... hints) noexcept
        -> Result<pointer, Error> {
        if (index > m_size) {
            return err(Error::InvArgs);
        }
        if (auto added = try_push_back(value, hints...); added.is_err()) {
            return added;
        }
        std::rotate(begin() + index, end() - 1, end());
        return ok(slot(index));
    }

    template <typename... Hints>
        requires AllocatorFor<A, T, Hints...> && std::is_nothrow_move_assignable_v<T>
    auto try_insert(size_type const index, value_type &&value, Hints const... hints) noexcept
        -> Result<pointer, Error> {
        if (index > m_size) {
            return err(Error::InvArgs);
        }
        if (auto added = try_push_back(std::move(value), hints...); added.is_err()) {
            return added;
        }
        std::rotate(begin() + index, end() - 1, end());
        return ok(slot(index));
    }

    /// Removes the element at |position|, and returns where the one after it is then.
    auto erase(iterator const position) noexcept -> iterator
        requires std::is_nothrow_move_assignable_v<T>
    {
        return erase(position, position + 1);
    }

    /// Removes [|first|, |last|), and returns where the element after them is then.
    auto erase(iterator const first, iterator const last) noexcept -> iterator
        requires std::is_nothrow_move_assignable_v<T>
    {
        // Nothing to remove would be each element moved onto itself.
        if (first != last) {
            truncate(static_cast<size_type>(std::move(last, end(), first) - begin()));
        }
        return first;
    }

    /// Removes the last element, if there is one.
    auto pop_back() noexcept -> void {
        if (!empty()) {
            truncate(m_size - 1U);
        }
    }

    /// Removes every element and keeps the storage.
    auto clear() noexcept -> void {
        truncate(0U);
    }

  private:
    struct Room {
        pointer buffer;
        size_type capacity;
    };

    [[nodiscard]]
    static constexpr auto max_capacity() noexcept -> size_type {
        constexpr auto TYPE_MAX = detail::max_allocation_count<T>();
        if constexpr (requires {
                          { allocator_type::max_size() } -> std::convertible_to<size_type>;
                      }) {
            return std::min(TYPE_MAX, static_cast<size_type>(allocator_type::max_size()));
        } else {
            return TYPE_MAX;
        }
    }

    [[nodiscard]]
    auto slot(size_type const index) noexcept -> pointer {
        return std::launder(m_data + index);
    }

    [[nodiscard]]
    auto slot(size_type const index) const noexcept -> const_pointer {
        return std::launder(m_data + index);
    }

    /// Destroys the elements from |n| on. They are out of the vector before their destructors run.
    auto truncate(size_type const n) noexcept -> void {
        auto const old_size = std::exchange(m_size, n);
        for (auto i = n; i < old_size; ++i) {
            std::destroy_at(slot(i));
        }
    }

    [[nodiscard]]
    auto next_capacity() const noexcept -> Result<size_type, Error> {
        constexpr auto LIMIT = max_capacity();
        if (m_capacity >= LIMIT) {
            return err(Error::CapacityOverflow);
        }
        if (m_capacity == 0U) {
            return ok(std::min(INITIAL_CAPACITY, LIMIT));
        }
        if (m_capacity > LIMIT / 2U) {
            return ok(LIMIT);
        }
        return ok(m_capacity * 2U);
    }

    /// The buffer to construct the next element in: this vector's, or when that is full a new one
    /// of next_capacity(), which emplace_into() makes this vector's.
    template <typename... Hints>
    auto room_for_one(Hints const... hints) noexcept -> Result<Room, Error> {
        if (m_size < m_capacity) {
            return ok(Room{m_data, m_capacity});
        }
        auto const next = next_capacity();
        if (next.is_err()) {
            return err(next.unwrap_err());
        }
        auto const new_capacity = next.unwrap();
        auto fresh = m_allocator.try_allocate(new_capacity, hints...);
        if (fresh.is_err()) {
            return err(fresh.unwrap_err());
        }
        return ok(Room{fresh.unwrap(), new_capacity});
    }

    template <typename... Args>
    auto emplace_into(Result<Room, Error> room, Args &&...args) noexcept -> Result<pointer, Error> {
        if (room.is_err()) {
            return err(room.unwrap_err());
        }
        auto const [buffer, new_capacity] = room.unwrap();
        // Before the elements move: |args| may refer to one of them.
        auto *const element = std::construct_at(buffer + m_size, std::forward<Args>(args)...);
        if (buffer != m_data) {
            relocate_to(buffer, new_capacity);
        }
        m_size += 1U;
        return ok(element);
    }

    /// Moves the elements into |buffer|, which has room for |capacity|, and gives the old one back.
    auto relocate_to(pointer const buffer, size_type const capacity) noexcept -> void {
        for (auto i = size_type{0}; i < m_size; ++i) {
            auto *const current = slot(i);
            std::construct_at(buffer + i, std::move(*current));
            std::destroy_at(current);
        }
        m_allocator.deallocate(m_data, m_capacity);
        m_data = buffer;
        m_capacity = capacity;
    }

    auto release() noexcept -> void {
        clear();
        m_allocator.deallocate(std::exchange(m_data, nullptr), std::exchange(m_capacity, 0U));
    }

    constexpr static size_type INITIAL_CAPACITY = 4U;

    [[no_unique_address]]
    allocator_type m_allocator{};
    pointer m_data = nullptr;
    size_type m_size = 0U;
    size_type m_capacity = 0U;
};

} // namespace ustl::collections

#endif // #ifndef USTL_COLLECTIONS_VEC_HPP
