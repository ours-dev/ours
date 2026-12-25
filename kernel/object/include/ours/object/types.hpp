/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_TYPES_HPP
#define OURS_OBJECT_TYPES_HPP 1

#include <ours/types.hpp>

#include <type_traits>

namespace ours::object {
class BtiDispatcher;
class ChannelDispatcher;
class EndpointDispatcher;
class EventRingDispatcher;
class ExceptionDispatcher;
class InterruptDispatcher;
class IommuDispatcher;
class JobDispatcher;
class PagerDispatcher;
class PmtDispatcher;
class PortDispatcher;
class PortObserver;
class ProcessDispatcher;
class ResourceDispatcher;
class SamplerDispatcher;
class SuspendTokenDispatcher;
class ThreadDispatcher;
class TimerDispatcher;
class VmaDispatcher;
class VmoDispatcher;

/// Associates one ABI ObjectType enumerator with its concrete Dispatcher class.
template <ObjectType Type, typename ConcreteType>
struct DispatcherEntry {
    static constexpr auto TYPE = Type;
    using Concrete = ConcreteType;
};

namespace detail {
    template <typename... Entries>
    consteval auto all_unique_object_types() -> bool {
        constexpr ObjectType TYPES[sizeof...(Entries)] = {Entries::TYPE...};
        for (usize i = 0; i < sizeof...(Entries); ++i) {
            for (usize j = i + 1; j < sizeof...(Entries); ++j) {
                if (TYPES[i] == TYPES[j]) {
                    return false;
                }
            }
        }
        return true;
    }

    template <typename T, typename... Entries>
    inline constexpr usize COUNT_CONCRETE =
        (static_cast<usize>(std::is_same_v<T, typename Entries::Concrete>) + ... + 0);

    template <ObjectType Type, typename... Entries>
    struct ConcreteLookup;

    template <ObjectType Type>
    struct ConcreteLookup<Type> {
        using Result = void;
    };

    template <ObjectType Type, typename Head, typename... Tail>
    struct ConcreteLookup<Type, Head, Tail...> {
        using Result = std::conditional_t<Head::TYPE == Type, typename Head::Concrete,
                                          typename ConcreteLookup<Type, Tail...>::Result>;
    };
} // namespace detail

/// Closed compile-time bidirectional registry mapping ABI ObjectType values to
/// concrete Dispatcher classes.
template <typename... Entries>
struct DispatcherList {
    static_assert(sizeof...(Entries) > 0, "DispatcherRegistry must not be empty");
    static_assert(sizeof...(Entries) <= 255, "DispatcherRegistry kind index must fit in u8");
    static_assert(((Entries::TYPE != ObjectType::None) && ...),
                  "DispatcherRegistry entries must use a non-None ObjectType");
    static_assert(detail::all_unique_object_types<Entries...>(),
                  "DispatcherRegistry contains duplicate ObjectType values");
    static_assert(((detail::COUNT_CONCRETE<typename Entries::Concrete, Entries...> == 1) && ...),
                  "DispatcherRegistry contains duplicate concrete Dispatcher classes");

    static constexpr usize COUNT = sizeof...(Entries);
    static constexpr ObjectType OBJECT_TYPES[sizeof...(Entries)] = {Entries::TYPE...};

    template <typename T>
    static constexpr bool CONTAINS = (std::is_same_v<T, typename Entries::Concrete> || ...);

    template <ObjectType Type>
    static constexpr bool HAS_OBJECT_TYPE = ((Entries::TYPE == Type) || ...);

    /// Returns the dense 0..COUNT-1 index for concrete dispatcher T.
    template <typename T>
        requires CONTAINS<T>
    static consteval auto kind_of() -> u8 {
        constexpr bool MATCHES[sizeof...(Entries)] = {
            std::is_same_v<T, typename Entries::Concrete>...};
        for (usize i = 0; i < sizeof...(Entries); ++i) {
            if (MATCHES[i]) {
                return static_cast<u8>(i);
            }
        }
        return 0;
    }

    /// Returns the registered ABI ObjectType for concrete dispatcher T.
    template <typename T>
        requires CONTAINS<T>
    static consteval auto type_of() -> ObjectType {
        return OBJECT_TYPES[kind_of<T>()];
    }

    /// Returns the ABI ObjectType for a dense registry index |kind|.
    [[nodiscard]]
    static constexpr auto object_type_of(u8 const kind) noexcept -> ObjectType {
        return OBJECT_TYPES[kind];
    }

    template <usize Index>
        requires(Index < COUNT)
    using ConcreteAt = typename Entries...[Index] ::Concrete;

    template <ObjectType Type>
        requires HAS_OBJECT_TYPE<Type>
    using ConcreteOf = typename detail::ConcreteLookup<Type, Entries...>::Result;
};

using DispatcherRegistry =
    DispatcherList<DispatcherEntry<ObjectType::Process, ProcessDispatcher>,
                   DispatcherEntry<ObjectType::Thread, ThreadDispatcher>,
                   DispatcherEntry<ObjectType::Vmo, VmoDispatcher>,
                   DispatcherEntry<ObjectType::Channel, ChannelDispatcher>,
                   DispatcherEntry<ObjectType::Port, PortDispatcher>,
                   DispatcherEntry<ObjectType::Interrupt, InterruptDispatcher>,
                   DispatcherEntry<ObjectType::Resource, ResourceDispatcher>,
                   DispatcherEntry<ObjectType::Job, JobDispatcher>,
                   DispatcherEntry<ObjectType::Vma, VmaDispatcher>,
                   DispatcherEntry<ObjectType::Iommu, IommuDispatcher>,
                   DispatcherEntry<ObjectType::Bti, BtiDispatcher>,
                   DispatcherEntry<ObjectType::Pmt, PmtDispatcher>,
                   DispatcherEntry<ObjectType::SuspendToken, SuspendTokenDispatcher>,
                   DispatcherEntry<ObjectType::Pager, PagerDispatcher>,
                   DispatcherEntry<ObjectType::Exception, ExceptionDispatcher>,
                   DispatcherEntry<ObjectType::Sampler, SamplerDispatcher>,
                   DispatcherEntry<ObjectType::Endpoint, EndpointDispatcher>,
                   DispatcherEntry<ObjectType::EventRing, EventRingDispatcher>,
                   DispatcherEntry<ObjectType::Timer, TimerDispatcher>>;

template <typename T>
concept RegisteredDispatcher = DispatcherRegistry::CONTAINS<T>;

} // namespace ours::object

#endif // #ifndef OURS_OBJECT_TYPES_HPP
