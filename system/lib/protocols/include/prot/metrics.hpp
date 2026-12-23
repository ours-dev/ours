/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_METRICS_HPP
#define PROT_METRICS_HPP 1

#include <span>
#include <string_view>

#include <ours/metrics.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>
#include <wire/wire.hpp>

/// Control-plane contracts for the multi-producer metrics system:
///
///   - ours.metrics.Registry (Producer -> metricsd):
///       Register   two-way  namespace + schema_vmo(RO) + data_vmo(RO) -> producer_id
///       Unregister two-way  producer_id -> status
///
///   - ours.metrics.Query (Client -> metricsd):
///       List       two-way  optional prefix -> ProducerInfo[]
///       Subscribe  two-way  producer_id -> schema_vmo(RO) + data_vmo(RO) + generation
///
/// The data plane is zero-copy: once a client obtains (schema_vmo, data_vmo) via Subscribe,
/// sampling reads shared memory directly using <ours/metrics.hpp> and <metrics/sample_fold.hpp>.
namespace prot::metrics {
inline constexpr auto REGISTRY_NAME = std::string_view{"ours.metrics.Registry"};
inline constexpr auto QUERY_NAME = std::string_view{"ours.metrics.Query"};

inline constexpr auto REGISTER =
    wire::method("ours.metrics/Registry.Register", wire::MethodKind::TwoWay);
inline constexpr auto UNREGISTER =
    wire::method("ours.metrics/Registry.Unregister", wire::MethodKind::TwoWay);

inline constexpr auto LIST = wire::method("ours.metrics/Query.List", wire::MethodKind::TwoWay);
inline constexpr auto SUBSCRIBE =
    wire::method("ours.metrics/Query.Subscribe", wire::MethodKind::TwoWay);

using Namespace = ours::metrics::FixedString<48>;

/// Strongly typed identifier assigned by metricsd upon registration.
struct ProducerId {
    u32 value = 0;

    [[nodiscard]]
    constexpr auto valid() const -> bool {
        return value != 0;
    }

    constexpr auto operator==(ProducerId const &) const -> bool = default;
};

struct ProducerInfo {
    ProducerId id{};
    u32 generation = 0;
    u32 metric_count = 0;
    Namespace ns{};

    constexpr auto operator==(ProducerInfo const &) const -> bool = default;
};

// Registry messages -------------------------------------------------------------------------------

struct RegisterRequest {
    u32 txid = 0;
    Namespace ns{};
    ours::Uandle schema_vmo = ours::Uandle::Invalid;
    ours::Uandle data_vmo = ours::Uandle::Invalid;
};

struct RegisterReply {
    ours::Status status = ours::Status::Ok;
    ProducerId id{};
};

struct UnregisterRequest {
    u32 txid = 0;
    ProducerId id{};
};

struct UnregisterReply {
    ours::Status status = ours::Status::Ok;
};

// Query messages ----------------------------------------------------------------------------------

struct ListRequest {
    u32 txid = 0;
    Namespace prefix{}; ///< Empty matches all visible producers.
};

struct ListReply {
    ours::Status status = ours::Status::Ok;
    std::span<ProducerInfo const> producers{};
};

struct SubscribeRequest {
    u32 txid = 0;
    ProducerId id{};
};

struct SubscribeReply {
    ours::Status status = ours::Status::Ok;
    u32 generation = 0;
    ours::Uandle schema_vmo = ours::Uandle::Invalid;
    ours::Uandle data_vmo = ours::Uandle::Invalid;
};

/// Read-only pair of VMOs owned or transferred by a producer/subscriber.
struct VmoPair {
    ours::Uandle schema_vmo = ours::Uandle::Invalid;
    ours::Uandle data_vmo = ours::Uandle::Invalid;

    [[nodiscard]]
    constexpr auto complete() const -> bool {
        return schema_vmo != ours::Uandle::Invalid && data_vmo != ours::Uandle::Invalid;
    }
};

static_assert(std::is_trivially_copyable_v<ProducerId>);
static_assert(std::is_trivially_copyable_v<ProducerInfo>);
static_assert(std::is_trivially_copyable_v<VmoPair>);
} // namespace prot::metrics

#endif // #ifndef PROT_METRICS_HPP
