/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_COUNTERS_HPP
#define PROT_COUNTERS_HPP 1

#include <span>
#include <string_view>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>
#include <wire/wire.hpp>

/// ours.boot.Counters, through which the root hands out the kernel's measurement counters: the two
/// read-only VMOs of <ours/counters.hpp>, the counts of every CPU and the descriptors that name
/// them. Its one method, Get, answers with both at once, since a count without its name means
/// nothing and a holder of one alone would hold nothing to read.
///
/// It is a built-in of the root and the only way to the counters: no component gets either VMO as
/// a startup handle. Routing is the only gate. The root answers every Get that reaches it without
/// asking who sent it, so what keeps the counters from a component is that no manifest offers it
/// the protocol. Both handles lack Write, so a holder can read and map them and pass them on, and
/// cannot change what another holder reads.
///
/// The ordinal is computed from the selector "ours.boot/Counters.Get" as this header is compiled
/// (wire::method). The Get is the header alone:
///
///   Get   two-way  (nothing)
///
/// and its Ok reply, the status at 16 as in every reply:
///
///   Get   u32 counts@20 (handle), u32 names@24 (handle)
///
/// A reply that is not Ok is the 24-byte status form with no handle, so a root that cannot
/// duplicate either VMO answers with a status rather than dropping the connection.
///
/// The protocol is closed: a message with any other ordinal (an ours.resource Get among them)
/// closes the connection, as does one its decoder refuses (InvArgs), without an epitaph.
namespace prot::counters {
/// The name a component finds the protocol under in its /svc.
inline constexpr auto NAME = std::string_view{"ours.boot.Counters"};

/// Get, which asks for the counts and the descriptors.
inline constexpr auto GET = wire::method("ours.boot/Counters.Get", wire::MethodKind::TwoWay);

/// The size of the Ok reply, which a server sizes its buffer by: the status form's 24 bytes and the
/// second handle's field.
inline constexpr auto GET_REPLY_SIZE = usize{28};

struct GetRequest {
    u32 txid;
};

/// The reply. |counts| and |names| are there when, and only when, |status| is Ok, and both are,
/// so a failure is written {.status = ...}.
struct GetReply {
    ours::Status status;
    ours::Uandle counts = ours::Uandle::Invalid;
    ours::Uandle names = ours::Uandle::Invalid;
};

/// The Get, encoded by a client into |bytes| and decoded by the server. The encoder refuses a txid
/// outside 1 to MAX_TXID (InvArgs) and a buffer too short (BufferTooSmall); the decoder refuses a
/// malformed request, and the Get of any other protocol, with InvArgs.
[[nodiscard]]
auto encode_get(std::span<u8> bytes, GetRequest const &request)
    -> ustl::Result<wire::Message, ours::Status>;

[[nodiscard]]
auto decode_get(wire::Message message) -> ustl::Result<GetRequest, ours::Status>;

/// The reply to the Get |txid|, encoded by the server and decoded by the client. A reply whose
/// status is not Ok is the status form: the encoder refuses a handle next to a failure, and an Ok
/// reply without both handles (InvArgs). A decoder's Err means the reply is malformed, or answers
/// another protocol's Get; the server's own failure is in the reply's |status|.
[[nodiscard]]
auto encode_get_reply(std::span<u8> bytes, std::span<ours::Uandle> handles, u32 txid,
                      GetReply const &reply) -> ustl::Result<wire::Message, ours::Status>;

[[nodiscard]]
auto decode_get_reply(wire::Message message, u32 txid) -> ustl::Result<GetReply, ours::Status>;
} // namespace prot::counters

#endif // #ifndef PROT_COUNTERS_HPP
