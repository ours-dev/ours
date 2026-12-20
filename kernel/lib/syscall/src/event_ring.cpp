/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/engine.hpp>
#include <ours/event_ring.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
using event_ring_k::KernelRingEngine;
using object::KernelHandle;
using object::ProcessDispatcher;
using object::VmoDispatcher;

namespace {
    constexpr u32 VALID_RING_ENTER_OPTIONS =
        std::to_underlying(RingEnterOptions::Wait) | std::to_underlying(RingEnterOptions::WaitSend);

    constexpr u32 VALID_SESSION_READ_OPTIONS = std::to_underlying(SessionReadOptions::Wait) |
                                               std::to_underlying(SessionReadOptions::Discard);

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(RingEnterOptions const options) noexcept -> bool {
        return (std::to_underlying(options) & ~VALID_RING_ENTER_OPTIONS) != 0u;
    }

    [[nodiscard]]
    constexpr auto has_unknown_session_read_options(SessionReadOptions const options) noexcept
        -> bool {
        return (std::to_underlying(options) & ~VALID_SESSION_READ_OPTIONS) != 0u;
    }

    FORCE_INLINE
    auto sync_sandbox_token(ProcessDispatcher &process, u64 const before, u64 const after) noexcept
        -> void {
        if (after != 0 && after != before) {
            process.set_sandbox_token(after);
        }
    }
} // namespace

/// Allocates a logical service Endpoint decoupling badged client routing identity from attached
/// physical SPSC worker EventRings.
auto endpoint_create(EndpointCreateOptions const options,
                     user_copy::UserOutPtr<CapToken> const cap_out) -> Status {
    if (options != EndpointCreateOptions::None ||
        !user_copy::is_user_range(cap_out.address(), sizeof(CapToken))) {
        return Status::InvArgs;
    }
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    CapToken minted = CapToken::Invalid;
    if (auto const st = engine.create_endpoint(domain_koid, options, &minted, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);

    if (auto const st = cap_out.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}

/// Allocates a pinned physically contiguous shared-memory EventRing (`16..256` entries) and
/// publishes both its capability token and its mappable VMO handle in rollback-safe order.
auto ring_create(RingCreateOptions const options, user_copy::UserOutPtr<CapToken> const cap_out,
                 user_copy::UserOutPtr<ours::Uandle> const vmo_out) -> Status {
    if (ring_capacity_from_options(options) == 0u ||
        !user_copy::is_user_range(cap_out.address(), sizeof(CapToken)) ||
        !user_copy::is_user_range(vmo_out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }

    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    CapToken minted = CapToken::Invalid;
    KernelHandle<VmoDispatcher> vmo;
    Rights vmo_rights = Rights::None;
    if (auto const st = engine.create_ring(domain_koid, options, &minted, &vmo, &vmo_rights,
                                           nullptr, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);

    auto handle =
        object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(vmo)), vmo_rights);
    if (!handle) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return Status::NoResource;
    }

    auto &table = process->handle_table();
    if (auto const st = cap_out.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }
    if (auto const st = vmo_out.copy_to_user(table.value_of(*handle)); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }

    auto _ = table.add(ustl::move(handle));
    return Status::Ok;
}

/// Derives a narrower or one-way badged capability from |src_cap| (`BadHandle > AccessDenied >
/// InvArgs`, design 4.5), rolling back the minted slot if copying |out_cap| faults.
auto cap_attenuate(CapToken const src_cap, CapRights const rights_mask, u64 const badge,
                   user_copy::UserOutPtr<CapToken> const out_cap) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    if (auto const st =
            engine.precheck_attenuate(domain_koid, src_cap, rights_mask, badge, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (!user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
        return Status::InvArgs;
    }

    CapToken derived = CapToken::Invalid;
    if (auto const st =
            engine.attenuate_cap(domain_koid, src_cap, rights_mask, badge, &derived, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    if (auto const st = out_cap.copy_to_user(derived); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, derived, CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}

/// Revokes |target_cap| and optionally posts a `BadgeRevoked` completion onto |notify_ring_cap|.
auto cap_revoke(CapToken const target_cap, CapToken const notify_ring_cap) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto const st = KernelRingEngine::global().revoke_cap(process->koid(), target_cap,
                                                          notify_ring_cap, &cached_tok);
    sync_sandbox_token(*process, before_tok, cached_tok);
    return st;
}

/// Commits up to |max_submit| SQ descriptors from |ring_cap| and reports committed submissions and
/// ready CQ completions, optionally blocking up to |deadline| on send backpressure (`WaitSend`)
/// and/or completion arrival (`Wait`). Resolves |ring_cap| ahead of option and pointer checks.
auto ring_enter(CapToken const ring_cap, u32 const max_submit, RingEnterOptions const options,
                Instant const deadline, user_copy::UserOutPtr<u32> const submitted_out,
                user_copy::UserOutPtr<u32> const cq_ready_out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    if (auto const st = engine.validate_enter_cap(domain_koid, ring_cap, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (has_unknown_enter_options(options) ||
        !user_copy::is_user_range(submitted_out.address(), sizeof(u32)) ||
        !user_copy::is_user_range(cq_ready_out.address(), sizeof(u32))) {
        return Status::InvArgs;
    }

    u32 submitted = 0;
    u32 cq_ready = 0;
    auto const st = engine.enter_ring(domain_koid, ring_cap, max_submit, options, deadline,
                                      &submitted, &cq_ready, &cached_tok);
    if (st != Status::Ok && st != Status::TimeOut && st != Status::ShouldWait) {
        return st;
    }
    if (auto const copy_st = submitted_out.copy_to_user(submitted); copy_st != Status::Ok) {
        return copy_st;
    }
    if (auto const copy_st = cq_ready_out.copy_to_user(cq_ready); copy_st != Status::Ok) {
        return copy_st;
    }
    return st;
}

/// Allocates an entangled bidirectional EventRing `Session` pair and publishes both `0b01`
/// capability `Uandle`s in rollback-safe order.
auto session_create(SessionCreateOptions const options,
                    user_copy::UserOutPtr<ours::Uandle> const out0,
                    user_copy::UserOutPtr<ours::Uandle> const out1) -> Status {
    if (options != SessionCreateOptions::None ||
        !user_copy::is_user_range(out0.address(), sizeof(ours::Uandle)) ||
        !user_copy::is_user_range(out1.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    ours::Uandle h0 = ours::Uandle::Invalid;
    ours::Uandle h1 = ours::Uandle::Invalid;
    if (auto const st = engine.create_session(domain_koid, options, &h0, &h1, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);

    if (auto const st = out0.copy_to_user(h0); st != Status::Ok) {
        auto _ =
            engine.revoke_cap(domain_koid, ours::uandle_to_cap(h0), CapToken::Invalid, &cached_tok);
        auto _ =
            engine.revoke_cap(domain_koid, ours::uandle_to_cap(h1), CapToken::Invalid, &cached_tok);
        return st;
    }
    if (auto const st = out1.copy_to_user(h1); st != Status::Ok) {
        auto _ =
            engine.revoke_cap(domain_koid, ours::uandle_to_cap(h0), CapToken::Invalid, &cached_tok);
        auto _ =
            engine.revoke_cap(domain_koid, ours::uandle_to_cap(h1), CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}

/// Enqueues a framed byte message and mixed capability/non-IPC `Uandle` array onto the peer half
/// of |session|, consuming |handles| on every post-copy failure path.
auto session_write(ours::Uandle const session, SessionWriteOptions const options,
                   user_copy::UserInPtr<u8 const> const bytes, u32 const num_bytes,
                   user_copy::UserInPtr<ours::Uandle const> const handles, u32 const num_handles)
    -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    return KernelRingEngine::global().write_session_user(*process, session, options, bytes,
                                                         num_bytes, handles, num_handles);
}

/// Dequeues the next message from |session| (optionally blocking up to |deadline| when
/// `SessionReadOptions::Wait` is set) and writes `(actual_handles << 32) | actual_bytes` to
/// |actual_counts| on `Ok` or `BufferTooSmall`.
auto session_read(ours::Uandle const session, SessionReadOptions const options,
                  Instant const deadline, user_copy::UserOutPtr<u8> const bytes,
                  user_copy::UserOutPtr<ours::Uandle> const handles, u32 const num_bytes,
                  u32 const num_handles, user_copy::UserOutPtr<u64> const actual_counts) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    if (has_unknown_session_read_options(options)) {
        // Resolve the session handle first (`BadHandle > BadType > AccessDenied > InvArgs`).
        auto const before_tok = process->sandbox_token();
        auto cached_tok = before_tok;
        if (auto const check = KernelRingEngine::global().validate_session_cap(
                process->koid(), session, CapRights::Receive, &cached_tok);
            check != Status::Ok) {
            return check;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        return Status::InvArgs;
    }

    u32 actual_b = 0;
    u32 actual_h = 0;
    auto const st = KernelRingEngine::global().read_session_user(
        *process, session, options, deadline, bytes, handles, num_bytes, num_handles, &actual_b,
        &actual_h);
    if ((st == Status::Ok || st == Status::BufferTooSmall) && !actual_counts.is_null()) {
        u64 const packed = (static_cast<u64>(actual_h) << 32u) | static_cast<u64>(actual_b);
        if (auto const copy_st = actual_counts.copy_to_user(packed); copy_st != Status::Ok) {
            return copy_st;
        }
    }
    return st;
}

/// Fuses `session_write` + blocking reply wait + `session_read` into a single system call.
auto session_call(ours::Uandle const session, SessionCallOptions const options,
                  Instant const deadline, user_copy::UserInPtr<SessionCallArgs const> const args,
                  user_copy::UserOutPtr<u32> const actual_bytes,
                  user_copy::UserOutPtr<u32> const actual_handles) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    if (args.is_null()) {
        return Status::InvArgs;
    }
    SessionCallArgs kargs{};
    if (auto const st = args.copy_from_user(&kargs); st != Status::Ok) {
        return st;
    }
    u32 actual_b = 0;
    u32 actual_h = 0;
    auto const st = KernelRingEngine::global().call_session_user(
        *process, session, options, deadline, kargs, &actual_b, &actual_h);
    if (st == Status::Ok || st == Status::BufferTooSmall) {
        if (!actual_bytes.is_null()) {
            if (auto const copy_st = actual_bytes.copy_to_user(actual_b); copy_st != Status::Ok) {
                return copy_st;
            }
        }
        if (!actual_handles.is_null()) {
            if (auto const copy_st = actual_handles.copy_to_user(actual_h); copy_st != Status::Ok) {
                return copy_st;
            }
        }
    }
    return st;
}
} // namespace ours::syscall
