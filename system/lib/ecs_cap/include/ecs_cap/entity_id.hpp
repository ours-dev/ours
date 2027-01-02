/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ECS_CAP_ENTITY_ID_HPP
#define ECS_CAP_ENTITY_ID_HPP 1

#include <ours/types.hpp>

namespace ecs_cap {
/// Failure codes shared across the ECS object pools, quota pools, and capability tables.
enum class Err : u8 {
    InvalidId = 0,
    InvalidCap = 1,
    AccessDenied = 2,
    QuotaExhausted = 3,
    PoolFull = 4,
    Revoked = 5,
};

/// Generational value handle naming one slot of a typed SoA object pool.
///
/// Odd generations denote a live slot; even generations (including default-constructed 0) denote
/// a free slot. Carrying |Tag| in the type prevents passing an identifier from one resource pool
/// into another without runtime type tags or virtual bases.
template <typename Tag>
struct EntityId {
    u32 index = 0;
    u32 generation = 0;

    [[nodiscard]]
    constexpr auto alive() const noexcept -> bool {
        return (generation & 1u) != 0u;
    }

    constexpr auto operator==(EntityId const &) const noexcept -> bool = default;
};

struct QuotaPoolTag {};

/// Identifies a budget node inside a QuotaLedger.
using QuotaId = EntityId<QuotaPoolTag>;
} // namespace ecs_cap

#endif // #ifndef ECS_CAP_ENTITY_ID_HPP
