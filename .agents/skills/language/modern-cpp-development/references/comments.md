# Comments

Read this before writing or changing a comment in C++. A comment says what the
code and its types cannot, in this tree's own terms. A sentence that has no
place below is not written.

## Function comments

The comment goes on the declaration; the definition does not repeat it. An
override that keeps the base's contract gets none.

Five slots, in this order, a bare `///` between them. A slot is left out when
it has nothing to hold. There is no sixth slot and no Doxygen tag.

```cpp
/// <Summary.>
///
/// Behavior: <prose.>
///
/// Returns:
///   - <Value>: <when>.
///
/// Pre:
///   - <what the caller has made true>.
///
/// Post:
///   - <what holds once the call returns>.
```

| Slot | Write it when | It holds | Limit |
|------|---------------|----------|-------|
| Summary | there is a comment | what the caller observes; an action starts with a verb ("Makes"), a `bool` with "Whether", a value with "The" | 1 sentence |
| Behavior | the signature leaves a question about inputs or effects open | units, rounding, alignment; empty and boundary input; special states; what else it touches | 4 sentences |
| Returns | it returns `Status` or `Result`, or a value the Summary does not explain | every value a caller can get and when; what `NONE` or 0 means | 2 lines an item |
| Pre | the caller must make something true that no type or annotation holds | what the function does not report when broken: it asserts or misbehaves. A condition it checks and reports belongs in Returns | 4 items, each one an assertion could check |
| Post | the call changes state | what holds after it returns, and what a failure leaves changed | 4 items, each one a test could assert |

A public function in a header has at least a Summary, unless the Summary could
only repeat the name. Then it has no comment.

A reason goes in the body, beside the line it explains, not in this comment.

Test each sentence before keeping it:

1. Which slot is it? None: delete it.
2. Does the name, a type or an annotation (`TA_REQUIRES`, `[[nodiscard]]`)
   already say it? Delete it. The generated document lists the annotations
   under Preconditions by itself.
3. Which line of code, or which outside rule, makes it true? If you cannot
   point to one, you are inventing a reason: delete it, or ask.

## Comments inside a body

Four kinds, at most 3 lines, above the statement they are about:

| Kind | Example |
|------|---------|
| An invariant the next lines rely on | `// The marker takes the page's place, so it asks the list for nothing.` |
| An order, or a race it closes | `// Write comes off every mapping first: a later store would reach both objects.` |
| A line that looks wrong and is right | `// No request: the node's lock is held throughout, so this cannot wait.` |
| A rule from outside the tree | a hardware or protocol rule, with the document and section |

For anything else, write no comment. If one still seems needed, rename or
extract until it is not.

## Never

- The names, parameter types or annotations again.
- The steps of the implementation ("first checks, then loops over").
- History: "now", "new", "no longer", "used to", "refactored", "fixed".
- Praise or guesses: "efficient", "robust", "should", "probably", "simply".
- Another operating system, as the reason for a design.
- A task file, a step or decision number, or a review discussion.
- A label on the next statement, or a placeholder in an empty stub.
- Open work framed as not worth doing (`for now`, `not worth`). Say what is
  missing and which symbol owns the next step.

## Examples

```cpp
/// Makes [offset, offset + size) read zero without committing a page to hold
/// the zeros.
///
/// Behavior: takes any byte range. A pinned page keeps its frame and is zeroed
/// in it.
///
/// Returns:
///   - Ok: done, also for an empty range.
///   - OutOfRange: the range is not inside the object.
///   - NotSupported: the object has a page source, or no pages of its own.
///   - OutOfMem: a zero marker cannot be added.
///
/// Post:
///   - A clone made before reads what it read.
///   - After OutOfMem a prefix may read zero, and calling again finishes it.
virtual auto zero(usize offset, usize size) -> Status;
```

Preconditions. The lock is not mentioned, since `TA_REQUIRES` says it:

```cpp
/// Makes every page of [offset, offset + len) read zero.
///
/// Behavior: leaves a zero marker only where a page further up would show
/// through.
///
/// Returns:
///   - Ok: done.
///   - OutOfMem: a zero marker cannot be added.
///
/// Pre:
///   - Both ends are page aligned and inside the node.
///   - The node has no page source.
///
/// Post:
///   - After OutOfMem the pages before the failed one read zero.
TA_REQUIRES(m_lock)
auto zero_pages_locked(usize offset, usize len) -> Status;
```

Summary alone, and nothing:

```cpp
/// Whether a mapping of this object is cached.
auto is_cached() const -> bool;

auto size() const -> usize;
```

What not to write. Every line of it fails:

```cpp
/// This function efficiently zeroes the given range.   // praise, repeats name
/// First it validates the arguments, then loops.       // implementation steps
/// @param offset The offset.                           // tag, repeats type
/// @return The status.                                 // which values? when?
/// Note: refactored to be more robust.                 // no such slot, history
```

## Generated documents

After writing or changing a comment in a header, and when a feature is done,
regenerate the documents of the headers it touched:

```bash
./ours check api PATH/TO/header.hpp...
```

Each header's public types and commented functions go to
`docs/api/<header path>.md`; do not edit that file. The script exits 1 and
names each comment you changed that is out of the structure above: fix those
and run it again.

## Checking

`./ours check api` checks the slots, their order and their limits. These check
part of the Never list. Neither can tell whether a sentence is true.

- `./ours check comments eyesight PATH...` on paths you touch; use
  `--fix` only after the report looks right.
- On production paths, add `--discouragement`; it must be clean before commit.
- `./ours check comments external-refs PATH...` reports comments
  that name another system.
- `./ours check comments` checks all non-test C++
  under `kernel/` and `system/`.

A type's comment and a file header are not held to the slots, only to the
Never list.
