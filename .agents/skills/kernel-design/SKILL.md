---
name: kernel-design
description: Design judgments and settled decisions for the ours kernel and system layers. Load before designing, changing or reviewing a mechanism or interface in kernel/ or system/ — where something goes, what its caller sees, its states, locking or lifetime, or Zircon vs Linux ("which layer should X go in", "how should X work", "X 该放哪一层", "X 怎么设计", "给个思路", "帮我 review 一下") — including syscalls and kernel objects, userabi, memory management, CpuLocal, scheduler and locking, timers, interrupts, phys and boot, userboot/init and filesystems. Not needed for a local fix that changes no interface, state, lock or lifetime.
---

# Kernel Design

A design is made in seven steps. Each produces something the next one works
on, and each has a test that fails it. Do them in order; a step that fails
goes back to the one that fed it, not forward with a note.

Before step 1, read the matching reference below, the code, and how Zircon
does it (Linux where the references say so).

## 1. Requirements

Produce: who calls, each operation they need, what they observe, and what the
subsystem must support later. Say what every other view of the same data
observes. A stub, an unused enum or an undefined declaration near the work is
a requirement.

Fails when an operation has no caller you can name, now or planned.

## The user's design

For a design that [docs/goals.md](../../../docs/goals.md) gives to the user
first, stop here. Hand over the requirements and the current state: the
callers, the code and the settled decisions that bind it. Leave out how
Zircon or Linux does it and every design or leaning of your own, and wait.

When theirs is in, run steps 2 to 7 yourself. Put each step's "fails when"
to their design as well as to yours, say where the two differ in owner,
states or lock, and add the row to the record in `docs/goals.md`.

## 2. Objects

Produce: for each object the design touches, what it owns, which invariants
it keeps, and what it never does.

Fails when an invariant needs two objects to keep it and neither is named as
its owner, or when a new object owns no invariant.

## 3. States × operations

Produce: a table. Rows are the states that differ in what must happen, the
columns are the operations, teardown included, and the argument cases that
behave differently. Every cell says the result, an error by name, or "cannot
happen" with what makes it so. Look for the one question that decides a whole
column: it is often the invariant.

Fails on an empty cell, or on "should not happen" with nothing enforcing it.
Too many cells to fill is a finding: restrict which objects may take the
operation, and run the step again.

## 4. Concurrency

Produce: for each cell that changes state, the context it runs in, the lock
that covers it from the check to the change, and the lock order. Say what
work is bounded and may run with interrupts off.

Fails when two operations can interleave on one object and you cannot say
which wins and what the loser sees, or whether an operation over a range can
be seen half done.

## 5. Failure and undo

Produce: each step that can fail (allocation, a fault from a source, a copy
to the user, being killed), and the state it leaves.

Fails when that state is not a row of the step 3 table.

## 6. Alternatives and choice

Produce: a second design that differs in structure — other owner, other
states or other lock — and what each costs on the common path and on the
others. When what already exists can be composed into the operation, that is
one of the two. Recommend one. List separately the choices that are the
user's.

Fails when the second design is one nobody would build.

## 7. What holds each rule

Produce: a table of the chosen design's rules. They are already written: the
invariants of step 2, every "cannot happen" of step 3, the lock and context of
step 4, the undo of step 5. For each, say what holds it, looked up by its
question in
[techniques.md](../language/modern-cpp-development/references/techniques.md):

| Rule | Who could break it | Held by | If not the compiler, why not |
|---|---|---|---|

Several rules on one object usually mean a combination:
[combinations.md](../language/modern-cpp-development/references/combinations.md)
has whole ones. For raw memory, ABI, or lifetime boundaries check
[memory-abi-and-safety.md](../language/modern-cpp-development/references/memory-abi-and-safety.md);
for atomics, fences, or lock annotations check
[concurrency-and-locking.md](../language/modern-cpp-development/references/concurrency-and-locking.md).
Only then write the interface in C++.

Fails when a rule is held by an `ASSERT` or a comment and no technique is named
that was looked at and why it does not fit. Fails also when a technique is in
the interface and no rule in the table asks for it.

## Writing it down

A design that is not small goes in `.agents/tasks/<topic>/DESIGN.md`, with
the step 3 table in it. For a risky interleaving in step 4, model it with
`formal-verify`. To review a design or code, run the same seven against what is
there, report what fails, and take the method from `cpp-code-review`.

## Settled decisions

Read the matching reference before proposing a change in its domain; what is
settled there is not reopened without a new reason. A new entry says what was
decided and why not the alternative. How the mechanism works belongs in the
code's comments or `docs/design/`.

| Domain | Reference |
|---|---|
| syscalls, kernel objects, userabi, vDSO, layering, trust boundaries | [references/layering.md](references/layering.md) |
| physical memory, MemMap, VmObject, user copies, CpuLocal, allocators | [references/mm.md](references/mm.md) |
| scheduler, threads, locking, wait queues, interrupts, timers, prof | [references/task.md](references/task.md) |
| phys, boot shim, physload, linker script, boot options, userboot/init, filesystems | [references/boot.md](references/boot.md) |
| naming conventions across kernel and system | [references/naming.md](references/naming.md) |

For C++ naming and language conventions, follow
[modern-cpp-development](../language/modern-cpp-development/SKILL.md) and its
[conventions](../language/modern-cpp-development/references/conventions.md),
with Zircon as secondary reference.

## Hands Off

- The Fair/EEVDF discipline (`kernel/kernel/task/fair.cpp` and
  `kernel/include/ours/task/fair.hpp`) belongs to the user: make no
  edits of any kind, including mechanical renames. Open a ticket for any
  bug found instead (`./ours ticket new`).
- An empty class, stub function, or uncalled init step is often
  scaffolding for planned work. Never delete one as cleanup; ask or
  leave it alone.
- `WEAK_LINK` on a generic implementation (such as libc `mem*` or NUMA
  stubs) is the hook for a later arch-optimised strong definition. Keep
  it.
