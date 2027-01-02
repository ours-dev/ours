---
name: protocol-and-api-design
description: Protocol, IPC, capability, and cross-boundary API/ABI design framework. Use when designing an IPC protocol, message framing, shared-memory ring (`EventRing`/VMO), capability/handle rights contract, syscall or userspace service API, or cross-module interface ("协议怎么设计", "IPC 契约怎么定", "接口/ABI 怎么演进", "背压和取消怎么处理", "design the IPC protocol for X", "design the API/ABI contract for X"). Pairs with `system-architecture` (overall decomposition) and `failure-and-budget-design` (FMEA and budgets).
---

# Protocol and API Design

Design **hard-to-misuse, bounded, evolvable boundaries** across processes,
services, kernel/user transitions, and major subsystem APIs. Most long-term
architectural debt comes from under-specified contracts: missing backpressure,
undefined cancellation, TOCTOU on shared memory, or unversioned wire structs.

## Reference Map

| Need | Reference |
|------|-----------|
| Transport selection (RPC vs ring vs port vs VMO), backpressure, flow control, cancellation, TOCTOU | [references/ipc-and-backpressure.md](references/ipc-and-backpressure.md) |
| Capability attenuation/revocation, binary ABI stability, versioning, error taxonomy | [references/abi-and-capabilities.md](references/abi-and-capabilities.md) |

## The 5-Gate Contract Design Protocol

Every new protocol, IPC surface, or cross-boundary API must clear all five
gates before implementation begins.

### Gate 1: Transport and Data-Movement Model

Choose the transport from the workload, not habit (see
[ipc-and-backpressure.md](references/ipc-and-backpressure.md)):
- **Control / request-response (`Channel` / RPC):** low frequency, handle
  transfer, small bounded payloads.
- **High-throughput async I/O (`EventRing` SQ/CQ + shared `VMO`):** batched
  requests, zero-copy payloads, explicit completion correlation (`user_data` /
  `tag`).
- **One-way signals / multiplexing (`Port` / signals):** readiness wakeups,
  peer-closed detection, timer/interrupt fan-in.

**Fails when:** bulk data is copied repeatedly through small control messages,
or a hot ring lacks explicit completion correlation and bounded depth.

### Gate 2: Authority and Capability Contract

Consult [abi-and-capabilities.md](references/abi-and-capabilities.md):
- **Minimum rights per handle:** name the exact rights (`READ`, `WRITE`,
  `TRANSFER`, `DUPLICATE`, badge/scope) required for each operation.
- **No confused deputy:** never accept a raw numeric ID (PID, physical address,
  global index) across a trust boundary where an unforgeable capability handle
  or badged endpoint should prove authority.
- **Revocation & peer-closed semantics:** state what happens to in-flight ops
  and derived handles when a handle is closed or revoked.

**Fails when:** a caller can forge another client's object ID, or revocation
leaves dangling access on derived handles.

### Gate 3: Complete Operation Contract Matrix

Write one table covering **every operation** on the boundary:

| Op | Preconditions & Rights | Exact Error Codes | Idempotent? | Backpressure / Queue Full | Cancellation / Peer-Closed |
|---|---|---|---|---|---|
| ... | ... | ... | Yes / Token / No | `ShouldWait` / credit block / drop | Clean abort / undo / drain |

Check these four classic traps:
1. **Partial progress:** for reads/writes/directory listings, specify short
   read/write semantics and pagination cursors explicitly (never silently drop
   entries or fail with vague `InvArgs`).
1. **No unbounded queues:** every queue, ring, or pending-request table has a
   compile-time or negotiated hard bound and an explicit overload response.
1. **Retry & idempotency:** separate retryable errors (`ShouldWait`, `Again`,
   `Interrupted`) from permanent errors (`InvArgs`, `NoSpace`, `PermDenied`).
   Any state-mutating op that callers may retry needs an idempotency key or
   explicit non-idempotent warning.
1. **Zero-output on error:** an operation that fails must not leave half-written
   caller out-parameters or leaked handles unless documented as partial I/O.

### Gate 4: Wire Layout, Shared-Memory Safety, and Evolution

Consult [abi-and-capabilities.md](references/abi-and-capabilities.md):
- **Explicit binary layout:** fixed-width integer types (`u32`, `u64`, `i64`),
  explicit reserved/padding fields initialized to zero, `static_assert` on
  `sizeof`, `alignof`, and `offsetof` for every wire/ABI struct.
- **Copy-once validation (anti-TOCTOU):** on shared memory (`VMO`, `EventRing`
  SQ/CQ, user pointers), copy every header/descriptor field into private local
  registers/stack **once**, validate the local copy, and act only on the local
  copy — never re-read shared RAM after validation.
- **Forward evolution:** include version/flags or extensible TLV/tagged frames
  so unknown flags fail closed (rejected with `NotSupported`, never silently
  ignored).

### Gate 5: Hostile-Caller & Fuzz Verification Plan

Every cross-boundary protocol or parser must specify:
- **Host unit tests** covering every error code, zero-length/max-length input,
  full queue, mid-flight peer disconnect, and revocation.
- **Fuzz target (`ours_fuzzer()`)** for any non-trivial wire decoder, frame
  parser, or on-disk format (run via `./ours test fuzz`).

## Red Flags to Reject on Sight

- Unbounded server-side `Vector`/queue allocated from untrusted client requests.
- Reading a shared-memory length/offset twice (once to validate, once to copy).
- Implicit padding bytes copied across trust boundaries (info leak / UB).
- Boolean flags with unclear meaning instead of explicit enums or typed options.
- Returning generic `Error` / `InvArgs` for both transient overload and
  permanent caller bugs.
