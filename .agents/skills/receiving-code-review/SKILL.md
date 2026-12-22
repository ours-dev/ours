---
name: receiving-code-review
description: Handle review feedback on code you wrote or maintain, whether from the user, another agent, a review run or a PR thread. Use when asked to address, apply or answer review comments ("按 review 改", "评审意见处理一下", "这几条意见看一下", "address the comments"). Not for reviewing code yourself (cpp-code-review).
---

# Receiving code review

A comment is a claim about the code. Check it, then act.

## Before changing anything

1. Read every item. Items are often related, so ask about any unclear one
   before implementing the others.
2. Check each against this tree:
   - Does the claim hold here?
   - Is the current code like that for a reason? Look at `git log`,
     `docs/design/` and `kernel-design`.
   - Would the change break a contract a caller relies on?
   - Is the thing it asks to improve used at all? If not, propose removing it.
3. Give each a verdict: accept, reject with evidence, or cannot verify, saying
   what would verify it.

A comment that contradicts a decision of the user's goes to the user. The
user's own direction is followed once understood; if it would cause a concrete
fault, name the fault once.

## Implementing

Take one item at a time: faults first, then small fixes, then refactors. Verify
each with the `verify` skill before the next, so that a regression has one
suspect. A comment that names a pattern usually has siblings: see
`variant-analysis`.

## Answering

Say what changed, or why not, with the evidence. Do not praise or thank the
comment. If your pushback was wrong, say what you checked and fix it.

On GitHub an inline comment is answered in its thread
(`gh api repos/{owner}/{repo}/pulls/{pr}/comments/{id}/replies`). Posting
needs the user's approval.
