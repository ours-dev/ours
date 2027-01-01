/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_TYPES_HPP
#define OURS_OBJECT_TYPES_HPP 1

#include <ours/types.hpp>

#include <type_traits>
#include <utility>

namespace ours::object {
class BtiDispatcher;
class ChannelDispatcher;
class EndpointDispatcher;
class EventRingDispatcher;
class ExceptionDispatcher;
class InterruptDispatcher;
class InterruptEventDispatcher;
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
class VirtualInterruptDispatcher;
class VmaDispatcher;
class VmoDispatcher;

/// A dispatcher's own class, as its index in DispatcherRegistry. Inside the
/// kernel only: a program sees the ObjectType, which several classes can share.
enum class DispatcherKind : u8 {};

/// One final Dispatcher class and the ABI ObjectType of its objects. Classes
/// that share a type and a base name that base as their family, and a lookup
/// for the family finds any of them.
template <ObjectType Type, typename ConcreteType, typename FamilyType = ConcreteType>
struct DispatcherEntry {
    static constexpr auto TYPE = Type;
    using Concrete = ConcreteType;
    using Family = FamilyType;
};

/// The closed list of Dispatcher classes. A class's place in it is its kind.
template <typename... Entries>
struct DispatcherList {
    static_assert(sizeof...(Entries) > 0, "DispatcherRegistry must not be empty");
    static_assert(sizeof...(Entries) <= 255, "DispatcherRegistry kind index must fit in u8");
    static_assert(((Entries::TYPE != ObjectType::None) && ...),
                  "DispatcherRegistry entries must use a non-None ObjectType");

    static constexpr usize COUNT = sizeof...(Entries);
    static constexpr ObjectType OBJECT_TYPES[sizeof...(Entries)] = {Entries::TYPE...};

    /// Whether T is the class of an entry.
    template <typename T>
    static constexpr bool CONTAINS = (std::is_same_v<T, typename Entries::Concrete> || ...);

    /// Whether T is the class or the family of an entry.
    template <typename T>
    static constexpr bool NAMES = ((std::is_same_v<T, typename Entries::Concrete> ||
                                    std::is_same_v<T, typename Entries::Family>) ||
                                   ...);

    template <ObjectType Type>
    static constexpr bool HAS_OBJECT_TYPE = ((Entries::TYPE == Type) || ...);

    /// Returns the kind of the final dispatcher class T.
    template <typename T>
        requires CONTAINS<T>
    static consteval auto kind_of() -> DispatcherKind {
        return static_cast<DispatcherKind>(first_named<T>());
    }

    /// Returns the ABI ObjectType of T's objects.
    template <typename T>
        requires NAMES<T>
    static consteval auto type_of() -> ObjectType {
        return OBJECT_TYPES[first_named<T>()];
    }

    /// Whether an object of |kind| is a T: of that class, or of that family.
    template <typename T>
        requires NAMES<T>
    [[nodiscard]]
    static constexpr auto is_a(DispatcherKind const kind) noexcept -> bool {
        u8 index = 0;
        return ((static_cast<DispatcherKind>(index++) == kind &&
                 (std::is_same_v<T, typename Entries::Concrete> ||
                  std::is_same_v<T, typename Entries::Family>)) ||
                ...);
    }

    /// Returns the ABI ObjectType of a dispatcher of |kind|.
    [[nodiscard]]
    static constexpr auto object_type_of(DispatcherKind const kind) noexcept -> ObjectType {
        return OBJECT_TYPES[std::to_underlying(kind)];
    }

    template <usize Index>
        requires(Index < COUNT)
    using ConcreteAt = typename Entries...[Index] ::Concrete;

  private:
    template <typename T>
    static consteval auto first_named() -> usize {
        constexpr bool MATCHES[sizeof...(Entries)] = {
            (std::is_same_v<T, typename Entries::Concrete> ||
             std::is_same_v<T, typename Entries::Family>)...};
        for (usize i = 0; i < sizeof...(Entries); ++i) {
            if (MATCHES[i]) {
                return i;
            }
        }
        std::unreachable();
    }
};

using DispatcherRegistry = DispatcherList<
    DispatcherEntry<ObjectType::Process, ProcessDispatcher>,
    DispatcherEntry<ObjectType::Thread, ThreadDispatcher>,
    DispatcherEntry<ObjectType::Vmo, VmoDispatcher>,
    DispatcherEntry<ObjectType::Channel, ChannelDispatcher>,
    DispatcherEntry<ObjectType::Port, PortDispatcher>,
    DispatcherEntry<ObjectType::Interrupt, InterruptEventDispatcher, InterruptDispatcher>,
    DispatcherEntry<ObjectType::Interrupt, VirtualInterruptDispatcher, InterruptDispatcher>,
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

/// A dispatcher class, or a family of them, that an object can be asked for.
template <typename T>
concept RegisteredDispatcher = DispatcherRegistry::NAMES<T>;

} // namespace ours::object

#endif // #ifndef OURS_OBJECT_TYPES_HPP
