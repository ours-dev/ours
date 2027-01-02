---
name: security-audit
description: Systematic security and attack-surface audit for kernel, syscall, IPC, capability, filesystem, and driver trust boundaries. Use when auditing privilege boundaries, user-copy/shared-memory TOCTOU, integer overflows, capability/badge revocation escapes, uninitialized memory info leaks, or untrusted input parsers ("安全审计", "攻击面排查", "权限绕过检查", "查 TOCTOU/越界/信息泄漏", "security audit of X", "check trust boundary in X"). Not for general C++ style review (cpp-code-review).
---

# Security Audit

Treat every input crossing a privilege boundary — syscalls, user pointers,
shared `VMO`/`EventRing` memory, IPC payloads, disk images, device descriptors,
and ELF/boot images — as **adversarially crafted** by an attacker trying to
crash the kernel, escalate privileges, or leak kernel memory.

## Reference Map

| Need | Reference |
|------|-----------|
| The 7 kernel/microkernel attack surfaces, red-team checklist, exploit patterns | [references/kernel-attack-surfaces.md](references/kernel-attack-surfaces.md) |

## The 4-Step Security Audit Protocol

### 1. Enumerate Trust Boundaries and Attacker Capabilities

Before reading line by line, list:
- **Entry points:** every syscall, IPC handler, shared-memory ring consumer,
  or parser exposed to a less-privileged caller.
- **Attacker powers:** can the caller mutate shared memory concurrently from
  another thread? Pass forged handles, huge lengths, overlapping slices,
  unaligned pointers, or revoked derived handles? Kill/suspend a thread mid-op?

### 2. Walk the 7 Attack Surfaces Systematically

Consult [kernel-attack-surfaces.md](references/kernel-attack-surfaces.md) and
check every entry point against all seven classes:
1. **Shared-memory & user-copy TOCTOU (double-fetch):** is any user/ring field
   read twice (once to validate, once to use)?
1. **Integer overflow, underflow, and truncation:** can `offset + len`,
   `count * sizeof(T)`, or `u64 -> u32`/`i64` narrowing bypass a bounds check?
1. **Capability & authority bypass:** are rights checked on the resolved handle
   *before* side effects? Can derived/badged handles escape revocation? Are raw
   indices or PIDs accepted instead of capabilities?
1. **Kernel memory info leaks:** are output structs zero-initialized including
   all padding bytes? Do error paths leak kernel pointers, stack bytes, or
   unzeroed physical pages?
1. **Resource exhaustion / DoS:** can an unprivileged caller trigger unbounded
   kernel heap allocation, unbounded spinlock hold time, or handle-table
   exhaustion?
1. **Pointer / lifetime / fault safety:** is `copy_from_user` / `copy_to_user`
   ever called under a spinlock or with preemption disabled? Can concurrent
   unmap/teardown cause UAF?
1. **Parser & on-disk/hardware trust:** can a malformed GPT/btreefs/ELF/PCI
   descriptor trigger OOB read, divide-by-zero, or infinite loop?

### 3. Classify Findings by Exploitability

Report every finding with:
- Exact `file:line` and concrete attacker input / race interleaving.
- Impact class: **Privilege Escalation (EoP)**, **Kernel Memory Corruption /
  Panic (DoS)**, **Kernel Info Leak**, or **Authority / Isolation Bypass**.
- Minimal structural fix (eliminating the bug class, not just patching one
  input) plus a regression test or `ours_fuzzer()` harness.

### 4. Harden and Scan for Variants

- Fix the root boundary and add a negative unit test (or fuzz corpus seed)
  proving the hostile input is rejected cleanly.
- Load `variant-analysis` after any high-severity finding to sweep sibling
  syscalls, dispatchers, and parsers for the same pattern.
