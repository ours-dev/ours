# Fault-Domain Isolation and the 10 Classic System Failure Modes

Use this catalog during Part 2 of `failure-and-budget-design` to populate your
FMEA matrix without missing non-obvious failure paths.

## 1. Fault-Domain Boundaries

A **fault domain** is the largest set of components that fails together when
one bug or hardware fault strikes:
- **Kernel fault domain:** a panic halts the entire machine. Therefore, kernel
  code must never trust userspace inputs, must handle OOM gracefully, and must
  minimize complexity inside Ring 0.
- **Userspace service / driver fault domain:** a crash kills only that process;
  the kernel reclaims its address space and handles and delivers `PeerClosed`
  to peers. Design callers so a single driver/service crash degrades only that
  device or mount, never panics `init` or unrelated services.
- **Session / client fault domain:** inside a multi-client service, track all
  state per client session so a misbehaving client can be dropped without
  corrupting shared structures or starving other clients.

## 2. The 10 Classic System Failure Modes (FMEA Checklist)

| # | Failure Mode | How It Breaks Real Systems | Required Structural Defense |
|---|---|---|---|
| 1 | **Peer crash mid-transaction** | Server holds lock or half-updated state waiting for client ack | Never hold shared locks across IPC; tie session state to handle lifetime and clean up on `PeerClosed` |
| 2 | **OOM mid-operation** | Allocation #2 fails after mutation #1 already changed shared state | Prepare-then-commit: allocate all nodes/pages up front before touching shared state, or maintain deterministic undo |
| 3 | **Full storage deadlock (`NoSpace`)** | COW filesystem needs a free block to write a truncate/unlink transaction, so user cannot free space! | Reserve dedicated emergency blocks for delete/truncate, or support in-place free on full volumes |
| 4 | **Slow consumer / ring saturation** | One stalled client fills server queues and blocks the event loop for everyone | Per-client bounded queues/credits + non-blocking dispatch + explicit backpressure or client eviction |
| 5 | **Torn write / crash mid-persist** | Power loss after writing data blocks but before metadata root (or vice versa) corrupts FS | Copy-on-write root swap or write-ahead log with CRC32/checksum + ordered flush barrier; test crash after every I/O |
| 6 | **Retry storm / thundering herd** | 100 clients immediately retry on error/wakeup, pegging CPU at 100% and starving recovery | Bounded retry count + exponential backoff + jitter; wake one waiter when only one can make progress |
| 7 | **Priority inversion across IPC** | High-priority task waits on low-priority server holding a shared resource | Propagate priority / inheritance where supported (`ChainLock`/PI in kernel), or avoid blocking high-prio paths on low-prio workers |
| 8 | **Orphan handles / VMO / FD leaks** | Error path returns early without releasing temporary handle or mapping | RAII guards / scope exits everywhere; track open counts in tests and assert zero net leak after error cases |
| 9 | **Stale cache / split-brain state** | Two layers cache metadata without an invalidation protocol; reads return resurrected or torn data | Single authoritative owner + generation/epoch counter or explicit invalidation callback |
| 10 | **Restart loop / poison pill** | A bad request crashes a service; supervisor restarts it; client replays the same request forever | Validate inputs defensively before acting, cap restart rate with backoff, and fail poison requests instead of crashing |
