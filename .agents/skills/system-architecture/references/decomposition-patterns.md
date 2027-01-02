# System Decomposition Patterns and Anti-Patterns

Use these patterns during Gates 2 and 3 of `system-architecture` to cut clean
subsystem boundaries in microkernel OSes (`ours`) and general systems alike.

## 1. Mechanism vs Policy Separation

| Layer | Owns | Must NOT Own | Example in `ours` |
|---|---|---|---|
| **Kernel mechanism** | Isolation, capability enforcement, address spaces, CPU time slicing, raw IPC transport | Filesystem layout, device naming, driver restart policy, mount tables | `kernel/object/` (`Channel`, `Port`, `EventRing`, `Vmo`) |
| **Userspace service policy** | Naming, namespace routing, filesystem metadata, volume topology, driver lifecycle | Direct physical memory access without granted capability | `system/service/init`, `btreefs`, `volume-manager` |
| **Library (`:core`)** | Pure algorithms, state machines, wire codecs, layout math | Process lifecycle, global singletons, direct hardware/syscall I/O | `system/lib/fsio`, host-testable `:core` libraries |

**Rule of thumb:** put something in the kernel **only** if it requires hardware
privilege, enforces an isolation boundary across mutually untrusting processes,
or cannot meet a measured latency/safety constraint in userspace.

## 2. Control Plane vs Data Plane

Separate infrequent setup/teardown/discovery from high-frequency data transfer:

- **Control plane** (low frequency, rich semantics): capability lookup, mount
  resolution, ring setup, VMO registration, topology reconfiguration, and
  health probes. Can use synchronous request/response (`Channel`) and richer
  validation.
- **Data plane** (high frequency, tight budget): block reads/writes, packet
  RX/TX, stream framing, telemetry samples. Should run over pre-negotiated
  shared memory (`VMO` + `EventRing` SQ/CQ) with zero per-op allocations and
  bounded syscalls (batching/doorbells).

**Warning sign:** if the hot data path does string path resolution, dynamic
capability discovery, or heap allocation per request, control and data planes
are tangled.

## 3. Capability and Namespace Topology

Prefer **explicit capability injection** over ambient global authority:
- A service starts with only the handles its parent (`init` / service manager)
  hands it — never a global "root" directory or raw physical memory handle
  unless its explicit role requires it.
- Route dependencies as a **tree or DAG** from supervisor -> services ->
  drivers. If service A needs service B and B needs A during startup, extract
  the shared primitive into a lower layer C or break the cycle with
  asynchronous readiness notifications.

## 4. Service Granularity: When to Split vs Merge

Split into separate processes / failure domains **only** when at least one
holds:
1. **Different trust level:** untrusted parser, third-party codec, or hardware
   driver interacting with DMA/MMIO.
2. **Independent fault/restart unit:** crashing a filesystem or block driver
   must not panic the kernel or take down unrelated services.
3. **Distinct scaling or resource-isolation unit:** needs independent memory
   caps or scheduling priority.

Keep inside one process (behind clean internal seams) when:
- Components share tightly coupled transactions that would otherwise require
  distributed locking or 2PC.
- Splitting forces chatty synchronous round-trips on the hot path with no
  trust-boundary gain.

## 5. Pure Core + Impure Shell (Testability Architecture)

Structure every complex subsystem into two explicit layers:
1. **Pure `:core` state machine / engine:** takes explicit inputs (buffers,
   clocks, block-device trait, transport interface), returns deterministic
   outputs/actions. Runs in milliseconds on the host under ASan/TSan/fuzzers.
2. **Thin runtime shell:** wires syscalls, IPC loops, threads, and hardware
   interrupts into the `:core` engine.

This makes 90% of bugs catchable in host unit tests and fuzzers before QEMU
even boots.

## 6. Classic Architectural Anti-Patterns

| Anti-Pattern | Symptom | Structural Fix |
|---|---|---|
| **God Service** | One binary owns routing, storage, UI, and auth; every PR touches it | Split by invariant owner; push pure logic into libraries |
| **Distributed Monolith** | N services require lockstep startup order and synchronous chains A->B->C->D | Collapse non-isolated hops or move to async event/ring boundaries |
| **Dual Source of Truth** | State cached in two services and patched via ad-hoc sync loops | Designate one authoritative owner; make other views read-only projections with explicit invalidation |
| **Leaky Pass-Through** | Wrapper layer mirrors every method and error code of the layer below | Apply the deletion test (`codebase-design`); delete or deepen the seam |
| **Implicit Ordering** | System only works if service A finishes init before B sends message 1 | Model readiness explicitly (capability handoff, state machine, or retryable `ShouldWait`) |
