# IPC Transport Selection, Backpressure, and Shared-Memory Safety

Use this playbook during Gates 1, 3, and 4 of `protocol-and-api-design`.

## 1. Choosing the Right IPC / Transport Mechanism

| Pattern | Best Primitive (`ours`) | Strengths | Failure Modes if Misused |
|---|---|---|---|
| **Control RPC & handle handoff** | `Channel` (request/response) | Strong message boundaries, carries capability handles, simple sync/async framing | High copy & syscall cost if used per 4 KiB I/O block |
| **High-throughput async I/O** | `EventRing` (SQ/CQ) + shared `VMO` | Zero-copy bulk data, batching amortizes syscalls, natural in-flight concurrency | Shared-RAM TOCTOU if kernel/server re-reads SQE; ring-full livelock without credit accounting |
| **Readiness & fan-in events** | `Port` + object signals | Single event loop waits on many objects, delivers `PeerClosed` cleanly | Losing edge-triggered signals if caller does not re-arm after draining |
| **One-shot large payload** | `VMO` transfer over `Channel` | Zero-copy handoff of immutable or paged buffers | Aliasing hazards if sender keeps writable mapping while receiver parses |

## 2. Backpressure and Bounded Queues

Every producer-consumer boundary **must** answer: *"What happens when the
producer is 10x faster than the consumer?"*

Pick one explicit policy — never an unbounded queue:

1. **Credit / window flow control (preferred for async rings):** consumer issues
   `N` in-flight credits (or ring capacity `K`). Producer cannot submit item
   `K+1` until a completion returns a slot. Memory is strictly `O(K)`.
1. **Explicit transient refusal (`ShouldWait` / `Again`):** server refuses new
   work immediately when its bounded queue is full, paired with a readiness
   signal so the client waits rather than spin-retrying.
1. **Bounded drop / coalesce (telemetry & metrics only):** drop newest or oldest
   and increment an explicit `dropped_count` counter (never drop silently).

**Never** solve backpressure by sleeping indefinitely inside a service's single
dispatcher thread while waiting on an untrusted client (causes head-of-line
deadlock across all other clients).

## 3. Cancellation, Deadlines, and Partial Progress

- **Asynchronous cancellation:** a cancel request (`Cancel(tag)`) is advisory
  until the server emits the matching completion (`Cancelled` or normal
  result). Never free a shared buffer until the completion arrives.
- **Deadlines:** prefer absolute monotonic deadlines (`Instant`) over relative
  durations (`Duration`) across IPC hops so retries do not silently extend
  budgets.
- **Short reads / partial writes / pagination:**
  - Byte streams and block I/O return exact bytes transferred (`<= requested`).
  - Directory/table listings take a caller-provided buffer size and an opaque
    resume cursor; if even one entry does not fit, return `BufferTooSmall` (or
    `InvArgs` with required size), never silently truncate.

## 4. Shared-Memory TOCTOU (Double-Fetch) Defense

Whenever memory is writable by a less-privileged peer (userland buffer,
`EventRing` submission queue, shared VMO):

```text
  UNSAFE:
    if (sqe->len <= max_len) {           // fetch #1 (peer mutates sqe->len here!)
        copy(dst, buf, sqe->len);        // fetch #2 -> OOB read/write!
    }

  SAFE (copy-once -> validate -> act):
    Sqe local = read_once(sqe);          // single volatile/atomic snapshot
    if (local.len > max_len) return InvArgs;
    copy(dst, buf, local.len);           // acts exclusively on private copy
```

- Validate all indices, offsets, lengths, and flags on the **private copy**.
- Check integer overflow (`offset + len`) using checked arithmetic before bounds
  checks.
- For ring indices (`head`, `tail`): load with `acquire`, mask/validate bounded
  distance `tail - head <= capacity`, store updates with `release`.
