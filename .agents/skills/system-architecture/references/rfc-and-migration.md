# RFC Writing, Door Classification, and Incremental Migration

Use this guide during Gates 4 and 6 of `system-architecture` so design docs
drive real decisions instead of becoming unread prose.

## 1. One-Way Doors vs Two-Way Doors

Classify every key architectural choice before investing effort:

| Door Type | Characteristics | Examples | Required Rigor |
|---|---|---|---|
| **One-way door** (high reversal cost) | Persisted on disk, exposed across ABI/IPC/syscall boundary, defines trust/ownership boundary, or couples N callers | Wire framing, `EventRing` layout, on-disk `btreefs` header, capability rights model, public CLI grammar | Full multi-option comparison, FMEA, adversarial review (`doubt-driven-development`), explicit user approval |
| **Two-way door** (cheap to reverse) | Private to one module/service, zero persisted state, hidden behind a seam | Internal hash map vs sorted array, cache size, helper split, local batch threshold | Pick the simplest clean option, document assumption, move on |

## 2. Multi-Option Trade-Off Matrix Template

Always compare **2–3 genuinely different architectures** (Option A, Option B,
Option C — never "good design vs obviously broken design"):

```markdown
| Axis | Option A: <name> | Option B: <name> | Option C: <name> |
|---|---|---|---|
| Single owner of invariant | ... | ... | ... |
| Hot-path cost (syscalls/copies) | ... | ... | ... |
| Fault blast radius | ... | ... | ... |
| Implementation & testability | ... | ... | ... |
| Reversal cost (1-way / 2-way) | ... | ... | ... |
| Fatal weakness / trigger to switch | ... | ... | ... |
```

Always state the **trigger to revisit**: *"We choose Option B because X; if
workload Y exceeds Z, we would revisit Option C."*

## 3. Strangler-Fig Incremental Migration (No Big-Bang Rewrites)

When replacing or reshaping a live subsystem, design a sequence of **atomic,
always-green steps**:

1. **Introduce the new seam** beside the old path (no behavior change; host
   tests pin both old and new contracts).
1. **Build and test the new implementation** behind the seam (unit tests,
   fuzzers, differential checks against the old implementation where possible).
1. **Cut over callers slice by slice** (or behind one clean build/runtime
   switch), verifying each slice with scoped tests.
1. **Delete the legacy path in the final step** — never leave two permanent
   mechanisms alive after migration completes.

**Rule:** every step in `PLAN.md` must leave the tree compiling, booting, and
passing its scoped tests. If a plan has a "steps 2–7 will be broken until step
8" gap, redesign the seam before writing code.

## 4. High-Signal `DESIGN.md` Checklist

Before finalizing `.agents/tasks/<topic>/DESIGN.md` (using
`.agents/tasks/TEMPLATE.md`), verify:
- [ ] Problem statement cites concrete evidence (bug, measurement, caller need).
- [ ] At least 3 explicit non-goals bound scope.
- [ ] Every box in the diagram appears in the ownership table with a clear
      invariant.
- [ ] Every cross-boundary arrow names its transport, direction, error mode,
      and backpressure rule.
- [ ] At least 2 real alternatives are compared honestly with rejection reasons.
- [ ] Migration steps keep every commit green and delete obsolete paths at the
      end.
- [ ] Acceptance criteria are measurable (exact tests, benchmarks, or fault
      scenarios).
