---
name: variant-analysis
description: Find every other place in the tree with the same defect or the same shape as one already understood. Use after a bug fix or a review finding, and whenever asked "还有没有同类问题", "别处是不是也这样", "这种写法还有哪里有", or "are there other places like this". Not for finding the first bug (systematic-debugging) or for reviewing one file (cpp-code-review).
---

# Variant analysis

A defect found once is a question about the whole tree: where else was the same
assumption made?

## 1. State the cause as a rule

Write one sentence of the form "X must hold whenever Y", about the cause rather
than the symptom. "A Mutex that changes owner records the new owner's CPU" finds
every path that changes the owner; "contenders spin too long" finds nothing. If
the sentence will not come, the original is not understood yet: go back to
`systematic-debugging`.

## 2. Match the original exactly

Write a search that finds the known site. Use `clangd` references and call
hierarchy for symbols, and `git grep -nP` for text. On this macOS `git grep -E`
matches nothing for `\b`, so use `-P`. A search that misses the known site is
wrong; its empty result says nothing about the tree.

## 3. Widen one thing at a time

Read every new hit before widening again, and stop when most hits are false.

| Widen      | From, to                                                  |
|------------|-----------------------------------------------------------|
| Name       | one function, the family: try, timeout, hand-off variants |
| Type       | one class, every class with the same contract             |
| Path       | success, then error, cancel, kill and teardown            |
| Layer      | its directory, then `kernel/`, `system/`, phys and tools  |

The last row is not optional: search the whole tree, not the module at hand.

## 4. Report every site

| Site        | Verdict                                | Evidence |
|-------------|----------------------------------------|----------|
| `file:line` | same defect, safe, or cannot tell      | why      |

A safe site says what makes it safe. Say what was not searched.

## 5. Decide what to do with them

Fix what the task covers. Open a ticket for each of the rest
(`./ours ticket new`, its `--detail` with the fields of
`docs/repairs/TEMPLATE.md`). When a type, a constraint or a lint can rule the
whole class out, propose that over a list of sites.
