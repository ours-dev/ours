/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/assert.hpp>
#include <ours/object/bti_dispatcher.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/exception_dispatcher.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/interrupt_event_dispatcher.hpp>
#include <ours/object/iommu_dispatcher.hpp>
#include <ours/object/job_dispatcher.hpp>
#include <ours/object/pager_dispatcher.hpp>
#include <ours/object/pmt_dispatcher.hpp>
#include <ours/object/port_dispatcher.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/resource_dispatcher.hpp>
#include <ours/object/sampler_dispatcher.hpp>
#include <ours/object/suspend_token_dispatcher.hpp>
#include <ours/object/thread_dispatcher.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>

#include <concepts>
#include <type_traits>
#include <utility>

namespace ours::object {
namespace {
    // Exhaustive switch without default: -Werror=switch rejects any new
    // ObjectType enumerator that has not been registered in DispatcherRegistry.
    consteval auto is_object_type_registered(ObjectType const type) -> bool {
        switch (type) {
            case ObjectType::Process:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Process>;
            case ObjectType::Thread:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Thread>;
            case ObjectType::Vmo:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Vmo>;
            case ObjectType::Channel:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Channel>;
            case ObjectType::Port:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Port>;
            case ObjectType::Interrupt:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Interrupt>;
            case ObjectType::Resource:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Resource>;
            case ObjectType::Job:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Job>;
            case ObjectType::Vma:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Vma>;
            case ObjectType::Iommu:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Iommu>;
            case ObjectType::Bti:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Bti>;
            case ObjectType::Pmt:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Pmt>;
            case ObjectType::SuspendToken:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::SuspendToken>;
            case ObjectType::Pager:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Pager>;
            case ObjectType::Exception:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Exception>;
            case ObjectType::Sampler:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Sampler>;
            case ObjectType::Endpoint:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Endpoint>;
            case ObjectType::EventRing:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::EventRing>;
            case ObjectType::Timer:
                return DispatcherRegistry::HAS_OBJECT_TYPE<ObjectType::Timer>;
            case ObjectType::None:
                return true;
        }
    }

    template <typename... Entries>
    consteval auto validate_registry(DispatcherList<Entries...>) -> bool {
        static_assert((std::is_base_of_v<Dispatcher, typename Entries::Concrete> && ...),
                      "Every registered dispatcher must derive from Dispatcher");
        static_assert(((!std::is_polymorphic_v<typename Entries::Concrete>) && ...),
                      "Dispatcher subclasses must not introduce a vtable");
        static_assert((std::is_final_v<typename Entries::Concrete> && ...),
                      "a dispatcher's kind names one class, which nothing may derive from");
        static_assert(
            (std::is_base_of_v<typename Entries::Family, typename Entries::Concrete> && ...),
            "a dispatcher derives from the family its entry names");
        static_assert((is_object_type_registered(Entries::TYPE) && ...),
                      "Every DispatcherRegistry entry must appear in is_object_type_registered");
        return true;
    }

    static_assert(!std::is_polymorphic_v<Dispatcher>, "Dispatcher must not have a vtable");
    static_assert(validate_registry(DispatcherRegistry{}));

    // The base's own hook is private, so only a class that has one of its own answers.
    template <typename Concrete>
    concept HasOwnOnZeroHandles = requires(Concrete &concrete) { concrete.on_zero_handles(); };

    template <typename Concrete>
    concept HasOwnRelatedKoid =
        !std::same_as<decltype(&Concrete::related_koid), decltype(&Dispatcher::related_koid)>;

    template <typename Concrete>
    concept HasOwnMintTarget =
        !std::same_as<decltype(&Concrete::mint_target), decltype(&Dispatcher::mint_target)>;

    // Calls |fn| with |self| as the class that |kind| names, or |fallback| when |fn| does not take
    // that class. The constraint on |fn|'s parameter says which classes have the hook, and the
    // others leave no code: a hook of few classes (mint_target = 1, related_koid = 4) is a few
    // direct comparisons, with no jump table and no indirect branch.
    template <typename Self, typename Fn, typename Fallback>
    FORCE_INLINE
    auto dispatch_matching(DispatcherKind const kind, Self &self, Fn &&fn, Fallback &&fallback)
        -> decltype(auto) {
        constexpr auto [... INDICES] = std::make_index_sequence<DispatcherRegistry::COUNT>{};
        template for (constexpr usize INDEX: {INDICES...}) {
            using RawConcrete = DispatcherRegistry::ConcreteAt<INDEX>;
            using Concrete =
                std::conditional_t<std::is_const_v<Self>, RawConcrete const, RawConcrete>;
            if constexpr (std::invocable<Fn &, Concrete &>) {
                if (kind == static_cast<DispatcherKind>(INDEX)) {
                    return fn(static_cast<Concrete &>(self));
                }
            }
        }
        return fallback();
    }
} // namespace

auto Dispatcher::on_zero_handles() -> void {
    dispatch_matching(
        kind(), *this,
        []<HasOwnOnZeroHandles Concrete>(Concrete &concrete) -> void {
            static_assert(std::is_same_v<decltype(concrete.on_zero_handles()), void>,
                          "on_zero_handles() must return void");
            concrete.on_zero_handles();
        },
        []() -> void {});
}

auto Dispatcher::outlives_its_holders() const -> bool {
    return is<JobDispatcher>() || is<ProcessDispatcher>() || is<ThreadDispatcher>();
}

auto Dispatcher::related_koid() const -> KoId {
    return dispatch_matching(
        kind(), *this,
        []<HasOwnRelatedKoid Concrete>(Concrete const &concrete) -> KoId {
            static_assert(std::is_same_v<decltype(concrete.related_koid()), KoId>,
                          "related_koid() must be const and return KoId");
            return concrete.related_koid();
        },
        []() -> KoId { return 0; });
}

auto Dispatcher::mint_target() -> ustl::Arc<Dispatcher> {
    return dispatch_matching(
        kind(), *this,
        []<HasOwnMintTarget Concrete>(Concrete &concrete) -> ustl::Arc<Dispatcher> {
            static_assert(std::is_same_v<decltype(concrete.mint_target()), ustl::Arc<Dispatcher>>,
                          "mint_target() must return ustl::Arc<Dispatcher>");
            return concrete.mint_target();
        },
        []() -> ustl::Arc<Dispatcher> { return {}; });
}

auto Dispatcher::rc_destroy(Dispatcher *const object) noexcept -> void {
    auto const kind = object->kind();
    DEBUG_ASSERT(std::to_underlying(kind) < DispatcherRegistry::COUNT, "corrupt dispatcher kind {}",
                 std::to_underlying(kind));
    dispatch_matching(
        kind, *object,
        []<typename Concrete>(Concrete &concrete) noexcept -> void { concrete.~Concrete(); },
        []() noexcept -> void { std::unreachable(); });
}
} // namespace ours::object
