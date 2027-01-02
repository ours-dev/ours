/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef USTL_IO_CIRCULAR_BUFFER_HPP
#define USTL_IO_CIRCULAR_BUFFER_HPP 1

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/error.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <cstddef>

namespace ustl::io {
/// A fixed-capacity FIFO ring: once full, pushing overwrites the oldest
/// element rather than failing or growing. That is what makes it right for
/// a device that must never block its producer -- an IRQ handler feeding
/// scancodes drops the stalest input instead of the newest.
///
/// Default construction allocates nothing, so an instance can live as a
/// static object built before the heap exists; call `try_resize()` once the
/// allocator is up to give it capacity. Until then the buffer holds
/// nothing and every push is discarded.
///
/// As in ustl::collections::Vec, only the elements the ring holds exist; the
/// storage around them is raw.
template <typename T, collections::AllocatorFor<T> A = collections::Allocator<T>>
class CircularBuffer final {
    static_assert(std::is_object_v<T>, "CircularBuffer values must be object types.");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "CircularBuffer values must be nothrow destructible.");
    static_assert(std::is_nothrow_move_constructible_v<T>,
                  "CircularBuffer values must be nothrow move constructible.");

  public:
    using value_type = T;
    using allocator_type = A;
    using size_type = std::size_t;
    using reference = value_type &;
    using const_reference = value_type const &;
    using pointer = value_type *;

    constexpr CircularBuffer() noexcept = default;

    constexpr explicit CircularBuffer(allocator_type allocator) noexcept
        : m_allocator(std::move(allocator)) {}

    CircularBuffer(CircularBuffer const &) = delete;
    auto operator=(CircularBuffer const &) -> CircularBuffer & = delete;

    CircularBuffer(CircularBuffer &&other) noexcept
        : m_allocator(other.m_allocator)
        , m_data(std::exchange(other.m_data, nullptr))
        , m_capacity(std::exchange(other.m_capacity, 0U))
        , m_head(std::exchange(other.m_head, 0U))
        , m_size(std::exchange(other.m_size, 0U)) {}

    auto operator=(CircularBuffer &&other) noexcept -> CircularBuffer & {
        if (this != std::addressof(other)) {
            release();
            m_allocator = other.m_allocator;
            m_data = std::exchange(other.m_data, nullptr);
            m_capacity = std::exchange(other.m_capacity, 0U);
            m_head = std::exchange(other.m_head, 0U);
            m_size = std::exchange(other.m_size, 0U);
        }
        return *this;
    }

    ~CircularBuffer() noexcept {
        release();
    }

    [[nodiscard]]
    auto empty() const noexcept -> bool {
        return m_size == 0U;
    }

    [[nodiscard]]
    auto full() const noexcept -> bool {
        return m_capacity != 0U && m_size == m_capacity;
    }

    [[nodiscard]]
    auto size() const noexcept -> size_type {
        return m_size;
    }

    [[nodiscard]]
    auto capacity() const noexcept -> size_type {
        return m_capacity;
    }

    /// Gives the buffer a new capacity, discarding whatever it held.
    ///
    /// Behavior: contents are dropped rather than migrated because a ring that has wrapped has no
    /// meaningful order to preserve across a resize, and callers do this during init while the
    /// buffer is empty.
    ///
    /// Returns:
    /// - Ok: capacity() is |capacity|
    /// - the allocator's Error, leaving the buffer unchanged
    template <typename... Hints>
        requires collections::AllocatorFor<A, T, Hints...>
    [[nodiscard]]
    auto try_resize(size_type const capacity, Hints const... hints) noexcept
        -> Result<void, collections::Error> {
        if (capacity == 0U) {
            release();
            return ok();
        }

        auto fresh = m_allocator.try_allocate(capacity, hints...);
        if (fresh.is_err()) {
            return err(fresh.unwrap_err());
        }

        release();
        m_data = fresh.unwrap();
        m_capacity = capacity;
        return ok();
    }

    /// Constructs an element at the back from |args|, dropping the oldest element if the ring is
    /// full.
    ///
    /// Behavior: overwriting is the defined behaviour of a full ring, not a failure; a push into a
    /// buffer that has no capacity yet is silently discarded.
    template <typename... Args>
        requires std::is_constructible_v<T, Args &&...>
    auto emplace_back(Args &&...args) noexcept -> void {
        if (m_capacity == 0U) {
            return;
        }

        if (m_size == m_capacity) {
            // Full: the slot is the oldest element's, so that one goes first and the head follows
            // it round. Constructed before destroying, since |args| may refer to that element.
            value_type replacement(std::forward<Args>(args)...);
            auto *const raw = m_data + m_head;
            std::destroy_at(std::launder(raw));
            std::construct_at(raw, std::move(replacement));
            m_head = advance(m_head);
        } else {
            std::construct_at(m_data + index_at(m_size), std::forward<Args>(args)...);
            m_size += 1U;
        }
    }

    /// Appends |value|, dropping the oldest element if the ring is full.
    auto push_back(value_type const &value) noexcept -> void
        requires std::is_copy_constructible_v<T>
    {
        emplace_back(value);
    }

    auto push_back(value_type &&value) noexcept -> void {
        emplace_back(std::move(value));
    }

    [[nodiscard]]
    auto pop_front() noexcept -> Option<value_type> {
        if (empty()) {
            return NONE;
        }

        auto *const head = slot(m_head);
        auto result = Option<value_type>(std::move(*head));
        std::destroy_at(head);
        m_head = advance(m_head);
        m_size -= 1U;
        return result;
    }

    [[nodiscard]]
    auto front() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(*slot(m_head));
    }

    [[nodiscard]]
    auto back() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(*slot(index_at(m_size - 1U)));
    }

    auto clear() noexcept -> void {
        while (!empty()) {
            std::destroy_at(slot(m_head));
            m_head = advance(m_head);
            m_size -= 1U;
        }
        m_head = 0U;
    }

  private:
    /// Index |offset| slots past m_head without adding m_head + offset (overflow-safe).
    [[nodiscard]]
    auto index_at(size_type const offset) const noexcept -> size_type {
        auto const tail_room = m_capacity - m_head;
        return offset < tail_room ? m_head + offset : offset - tail_room;
    }

    [[nodiscard]]
    auto advance(size_type const index) const noexcept -> size_type {
        return index == m_capacity - 1U ? 0U : index + 1U;
    }

    [[nodiscard]]
    auto slot(size_type const index) noexcept -> pointer {
        return std::launder(m_data + index);
    }

    auto release() noexcept -> void {
        clear();
        m_allocator.deallocate(std::exchange(m_data, nullptr), std::exchange(m_capacity, 0U));
    }

    [[no_unique_address]]
    allocator_type m_allocator{};
    pointer m_data = nullptr;
    size_type m_capacity = 0U;
    /// Index of the oldest element; the ring runs forward from here.
    size_type m_head = 0U;
    size_type m_size = 0U;
};

} // namespace ustl::io

#endif // #ifndef USTL_IO_CIRCULAR_BUFFER_HPP
