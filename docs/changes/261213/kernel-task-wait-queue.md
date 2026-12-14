# kernel-task-wait-queue changes

## Name the OwnedWaitQueue direction flag in SCREAMING_SNAKE_CASE (2026-12-13)

**Files**
- `kernel/kernel/task/owned_wait_queue.cpp` — `FromThreadToOwq` becomes `THREAD_TO_OWQ`, at its definition and its two uses

**Symptom**
Latent, cannot be triggered today. The name is read as a type or a function, and `.clang-tidy` asks for another spelling.

**Cause**
`FromThreadToOwq` is a `constexpr static` variable template: a name with static storage that holds a `bool`. The repository's rule for that is `SCREAMING_SNAKE_CASE`, and the rule is what `.clang-tidy` checks. `UpperCamelCase` is the spelling of a type, so at `if constexpr (FromThreadToOwq<Upstream, Downstream>)` a reader cannot tell whether the angle brackets name a type or ask a yes-or-no question. The all-capitals spelling says it is a value fixed at compile time.

**Change**
Before:

```cpp
constexpr static auto FromThreadToOwq =
    std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>;
```

After:

```cpp
constexpr static auto THREAD_TO_OWQ =
    std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>;
```

The meaning, the template parameters and both `if constexpr` branches are unchanged. The trailing comment on the first use moved by a few columns because clang-format realigned the changed line.

**Reference**
None, this project's own style rule: static-storage variables are `SCREAMING_SNAKE_CASE` (`modern-cpp-development`).

**Verification**
`python3 .agents/skills/verify/scripts/boot_check.py --out out/cleanup`: build ok, `dbg PASS` (46 passed, 5 skipped, 0 failed), `rel PASS` (44 passed, 8 skipped, 0 failed), `host-tests PASS` (186 passed).

**Deliberately not done**
Other `UpperCamelCase` variables in `kernel/kernel/task` were not searched for. This change is the one name that was already being edited.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is a variable template with a `bool` value a "variable" for naming, though it takes template arguments?
- What does `if constexpr` do with the branch whose condition is false, and why does that need the flag to be a compile-time value?
- Which two types make `THREAD_TO_OWQ` true, and what does the other branch of `begin_propagate` assume instead?
