# Capability Contracts, Binary ABI Stability, and Error Taxonomy

Use this reference during Gates 2, 3, and 4 of `protocol-and-api-design`.

## 1. Capability and Authority Rules

- **Least privilege by construction:** hand out the narrowest capability
  possible (e.g., read-only VMO handle, badged directory sub-handle, single
  device channel rather than bus-wide handle).
- **Rights attenuation:** duplicating or transferring a handle may only
  **remove** rights, never amplify them.
- **Revocation propagation:** if capability `B` is derived from `A` (badged
  handle, sub-VMO, delegated channel), specify whether revoking `A` revokes `B`
  and prove no cached pointer or derived handle escapes the check.
- **Peer-closed cleanup:** every stateful server tracks per-client resources
  keyed to the client's endpoint/session handle so closing the handle (or
  client crash) deterministically reclaims all locks, watches, and buffers.

## 2. Binary ABI and Wire Struct Rules

Any struct crossing a syscall, IPC message, shared ring, or on-disk boundary
must obey all six rules:

1. **Fixed-width types only:** `u8`/`u16`/`u32`/`u64`/`i64` (never `long`,
   `size_t`, `bool`, or unfixed `enum` without explicit underlying integer type
   like `enum class Op : u32`).
1. **Zero implicit padding:** align fields naturally and insert explicit
   `u8 reserved[N]` / `u32 pad` fields; zero-initialize every outgoing struct so
   stack garbage never leaks across trust boundaries.
1. **Compile-time layout proofs:** guard every ABI struct with `static_assert`
   checking `sizeof(T)`, `alignof(T)`, `offsetof(T, field)`, and
   `std::is_trivially_copyable_v<T>`.
1. **No raw pointers across address spaces:** pass offsets into a negotiated
   VMO or explicit `(vmo_handle, offset, length)` tuples.
1. **Fail-closed unknown flags/versions:**
   - Reject unknown bitflags (`(flags & ~kKnownMask) != 0` returns
     `Status::NotSupported`).
   - Reject non-zero reserved fields on strict v1 protocols so future versions
     can safely repurpose them.
1. **Extensible evolution:** reserve a version/header word or use tagged
   records `(u32 tag, u32 size, payload)` when fields will grow over time.

## 3. Clean Error Taxonomy

Do not collapse distinct failure classes into one catch-all status code. Every
caller decides its next action based on the error class:

| Error Class | Meaning | Caller Action | Typical `Status` |
|---|---|---|---|
| **Transient / Backpressure** | Valid call, resource temporarily busy or empty | Wait on readiness signal or retry with bounded backoff | `ShouldWait`, `Again`, `TimedOut`, `Interrupted` |
| **Resource Exhaustion** | Hard capacity hit (RAM, disk blocks, handle table) | Shed load, reclaim, or propagate upward | `NoMem`, `NoSpace`, `OutOfRange` |
| **Caller Bug / Invalid Input** | Violated precondition, malformed frame, bad offset | Fix caller; never retry blindly | `InvArgs`, `BadState`, `NotSupported` |
| **Authority / Security** | Missing right or revoked capability | Fail closed; do not retry | `PermDenied`, `BadHandle`, `AccessDenied` |
| **Peer / Fault-Domain Loss** | Remote service crashed or closed endpoint | Tear down session, invalidate caches, reconnect if idempotent | `PeerClosed`, `Canceled`, `IoError` |
