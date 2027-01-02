/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SVC_CORO_STATE_VAULT_HPP
#define SVC_CORO_STATE_VAULT_HPP 1

#include <ours/types.hpp>

#include <span>
#include <type_traits>

#include <cstddef>
#include <cstdint>

#include <svc_coro/contract.hpp>
#include <ustl/result.hpp>

namespace svc_coro {
enum class VaultErr : u8 {
    BufferTooSmall = 0,
    Misaligned = 1,
};

template <typename Schema>
concept VaultCompatible = std::is_trivially_copyable_v<Schema> && std::is_standard_layout_v<Schema>;

/// Pointer-free Structure-of-Arrays state store placed inside a supervisor-owned shared FrameObject
/// mapping so stateful services survive crashes and binary hot-swaps without losing client state.
template <Symbol VaultTag, VaultCompatible StateStruct>
class StateVault final {
  public:
    static constexpr u64 MAGIC = VaultTag.fnv1a_64();

    struct Layout {
        u64 magic = 0;
        u32 schema_size = 0;
        u32 boot_generation = 0;
        StateStruct state{};
    };

    [[nodiscard]]
    static auto attach_or_init(std::span<std::byte> const backing_pages) noexcept
        -> ustl::Result<StateVault, VaultErr> {
        if (backing_pages.size() < sizeof(Layout)) {
            return ustl::err(VaultErr::BufferTooSmall);
        }
        auto const addr = reinterpret_cast<std::uintptr_t>(backing_pages.data());
        if ((addr % alignof(Layout)) != 0u) {
            return ustl::err(VaultErr::Misaligned);
        }

        auto *const header = reinterpret_cast<Layout *>(backing_pages.data());
        if (header->magic != MAGIC ||
            header->schema_size != static_cast<u32>(sizeof(StateStruct))) {
            *header = Layout{
                .magic = MAGIC,
                .schema_size = static_cast<u32>(sizeof(StateStruct)),
                .boot_generation = 1u,
                .state = StateStruct{},
            };
        } else {
            header->boot_generation += 1u;
        }
        return ustl::ok(StateVault{header});
    }

    [[nodiscard]]
    auto state() noexcept -> StateStruct & {
        return m_layout->state;
    }

    [[nodiscard]]
    auto state() const noexcept -> StateStruct const & {
        return m_layout->state;
    }

    [[nodiscard]]
    auto boot_generation() const noexcept -> u32 {
        return m_layout->boot_generation;
    }

  private:
    explicit constexpr StateVault(Layout *const layout) noexcept : m_layout(layout) {}

    Layout *m_layout;
};
} // namespace svc_coro

#endif // #ifndef SVC_CORO_STATE_VAULT_HPP
