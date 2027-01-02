# Kernel and Microkernel Attack Surfaces Checklist

Use this checklist during Step 2 of `security-audit`.

## 1. Double-Fetch / Shared-Memory TOCTOU

- **Where:** syscall user-pointer args, `EventRing` SQE/CQE slots, shared
  `VMO` IPC buffers.
- **Bug shape:** validating `user_ptr->len` and then passing `user_ptr->len`
  again to a copy or indexing loop while a second user thread flips the field.
- **Fix:** copy once into a private local struct (`copy_from_user` or atomic
  load), validate the private copy, and never re-read shared memory.

## 2. Integer Overflow, Signedness, and Truncation

- **Bug shapes:**
  - `if (offset + size > limit)` wraps around `u64` max to a small number.
  - `count * sizeof(Entry)` overflows before `kmalloc` / `Box` allocation.
  - Casting `usize`/`u64` to `u32` or `isize` drops high bits or turns negative.
- **Fix:** use checked arithmetic (`checked_add` / `checked_mul` or
  `size <= limit && offset <= limit - size`) and keep unsigned fixed widths.

## 3. Capability, Rights, and Revocation Escapes

- **Bug shapes:**
  - Missing `Rights::READ` / `Rights::WRITE` / `Rights::TRANSFER` check on a
    fast path or helper syscall.
  - Badged or derived handle keeps operating after the parent capability is
    revoked.
  - Side effect (mutating state, allocating object) happens before all handles
    and rights are validated.
- **Fix:** validate all handles and rights upfront before any mutation; enforce
  revocation on the single authoritative capability lookup path.

## 4. Information Leaks Across Trust Boundaries

- **Bug shapes:**
  - Copying a C++ struct with implicit compiler padding to userspace without
    zeroing the full object (`T out{};` or explicit `memset`).
  - Returning a freshly allocated physical page to userspace without zeroing.
  - Leaking raw kernel virtual/physical addresses in error logs or user structs.
- **Fix:** explicit padding fields + zero-initialization (`{}`), zeroed PMM
  pages before user mapping, opaque handle IDs instead of raw kernel pointers.

## 5. Unprivileged DoS and Unbounded Kernel Work

- **Bug shapes:**
  - Kernel allocates `count` entries from an uncapped user argument.
  - Unbounded `while` loop under a spinlock or IRQ-disabled section driven by
    user-controlled ring depth or handle count.
- **Fix:** enforce explicit compile-time upper bounds on batch/vector lengths,
  bound work per syscall/spinlock acquisition, and return `InvArgs` or partial
  progress (`ShouldWait`).

## 6. Faultable Accesses in Atomic Contexts

- **Bug shape:** calling user-copy (`copy_from_user`/`copy_to_user`) while
  holding a spinlock or with preemption/IRQs disabled — a demand-paged user
  page triggers a page fault that cannot sleep or take the VMM lock.
- **Fix:** copy user inputs into kernel buffers before acquiring spinlocks, and
  copy outputs back after releasing them.

## 7. Untrusted Parsers (Disk, ELF, Device Tree, IPC)

- **Bug shapes:** malformed block count, circular B-tree/FAT pointer, negative
  offset, zero divisor, or length larger than buffer in `btreefs`, `ours_gpt`,
  `volume-manager`, ELF loader, or DTB/ACPI parsers.
- **Fix:** every parser validates bounds strictly, caps recursion/loop depth,
  lives in a host-testable `:core` library, and has an `ours_fuzzer()` target
  run via `./ours test fuzz`.
