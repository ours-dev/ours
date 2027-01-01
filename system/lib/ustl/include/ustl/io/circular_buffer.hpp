/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef USTL_IO_CIRCULAR_BUFFER_HPP
#define USTL_IO_CIRCULAR_BUFFER_HPP 1

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/error.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

#include <memory>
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
/// static object built before the heap exists; call `resize()` once the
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

    /// Gives the buffer a new capacity, discarding whatever it held. The
    /// contents are dropped rather than migrated because a ring that has
    /// wrapped has no meaningful order to preserve across a resize, and
    /// the one caller does this during init while the buffer is empty.
    auto resize(size_type capacity) noexcept -> Result<void, collections::Error> {
        if (capacity == 0U) {
            release();
            return ok();
        }

        auto fresh = m_allocator.try_allocate(capacity);
        if (fresh.is_err()) {
            return err(fresh.unwrap_err());
        }

        release();
        m_data = fresh.unwrap();
        m_capacity = capacity;
        return ok();
    }

    /// Appends |value|, dropping the oldest element if the ring is full.
    /// Returns nothing on purpose: overwriting is the defined behaviour of
    /// a full ring, not a failure. A push into a buffer that has no
    /// capacity yet -- see the class comment -- is silently discarded.
    auto push_back(value_type const &value) noexcept -> void {
        if (m_capacity == 0U) {
            return;
        }

        auto *const slot = m_data + (m_head + m_size) % m_capacity;
        if (m_size == m_capacity) {
            // Full: the slot is the oldest element's, so that one goes first and the head follows
            // it round. Copied before, since |value| may be that element.
            auto copy = value;
            std::destroy_at(slot);
            std::construct_at(slot, std::move(copy));
            m_head = (m_head + 1U) % m_capacity;
        } else {
            std::construct_at(slot, value);
            m_size += 1U;
        }
    }

    [[nodiscard]]
    auto pop_front() noexcept -> Option<value_type> {
        if (empty()) {
            return NONE;
        }

        auto result = Option<value_type>(std::move(m_data[m_head]));
        std::destroy_at(m_data + m_head);
        m_head = (m_head + 1U) % m_capacity;
        m_size -= 1U;
        return result;
    }

    [[nodiscard]]
    auto front() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(m_data[m_head]);
    }

    [[nodiscard]]
    auto back() noexcept -> Option<reference> {
        return empty() ? NONE : Option<reference>(m_data[(m_head + m_size - 1U) % m_capacity]);
    }

    auto clear() noexcept -> void {
        while (!empty()) {
            std::destroy_at(m_data + m_head);
            m_head = (m_head + 1U) % m_capacity;
            m_size -= 1U;
        }
        m_head = 0U;
    }

  private:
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
