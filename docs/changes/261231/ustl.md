# ustl changes

## Title: a Vec constructs the elements it has and destroys those it removes (T-0068) (2026-12-31)

**Files**
- `system/lib/ustl/include/ustl/collections/vec.hpp`: raw storage, and the `try_` names
- `system/lib/ustl/include/ustl/collections/allocator.hpp`: the concept `AllocatorFor`
- `system/lib/ustl/include/ustl/io/circular_buffer.hpp`: the same storage rule
- `kernel/lib/ktl/include/ktl/allocator.hpp`, `xarray.hpp`: the kernel heap as an allocator that takes flags
- `kernel/object/`, `kernel/platform/pc/interrupt.cpp`, `kernel/kernel/irq/domain.cpp`, `kernel/lib/userabi/src/userboot.cpp`, `kernel/lib/sampler/`: the callers
- `system/lib/ustl/test/vec_test.cpp`, `circular_buffer_test.cpp`, `kernel/tests/ktl_vec_test.cpp`, `heap_test.cpp`, `sampler_claim_test.cpp`

**Symptom**
An `Arc` in a vector of three outlived its removal: after `pop_back()` the object still had 4 owners where 3 were left, and after `clear()` 4 where 1 was. A type without a default constructor could not be kept in a `Vec` at all. A message of 64 handles took a 1024-byte object for 512 bytes of pointers.

Separately, since T-0067, `sampler_create` answered NoMemory for a session of the largest size the ABI allows.

**Cause**
`Vec` took its storage as `new T[n]()`. Every slot was then a living object from the allocation to the deallocation, and the size only said which of them counted. Removing an element had nothing to destroy, adding one assigned over an object nobody had asked for, and the array carried the count that `delete[]` needs.

The sampler keeps one array for every possible CPU, up to 4 MiB each. `new` used to send such a request to vmalloc; since T-0067 the heap serves no more than 4 MiB and vmalloc is asked for by name. That change looked for callers above the limit and missed this one, whose size is only known at run time.

**Change**
- The storage is raw. An element is constructed when it is added and destroyed when it is removed; growing moves each one once.
- `reserve`, `resize`, `push_back`, `emplace_back` and `insert` are `try_reserve` and so on. All but `try_emplace_back` take the allocator's hints last, which in the kernel are allocation flags: `vec.try_push_back(value, mm::ALLOC_ATOMIC)`.
- An element may be added from the vector itself, since it is constructed before the others move.
- A message reserves its handle slots and moves the handles in, where it used to make 64 empty ones first.
- A sampling session's records are in a `heap::VmBuffer`.

The protocol is `try_allocate(n, hints...)` and `deallocate(p, n)` on an allocator object, as `BTree` and `RadixTree` have it, where the ticket proposed a static `allocate()`.

**Reference**
None.

**Verification**
Before: a three-`Arc` probe against the old header printed 4, 4 and 4 owners after `pop_back()`, `resize(1)` and `clear()`, where 3, 2 and 1 are right, and the new sampler test failed with NoMemory. Taking the destroy out of the new `Vec` fails the host test at `pop_back()`.

After: `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 355, no failures. The host tests under ASan with UBSan, TSan and LSan: 255 each. The kernel under UBSan: 53, 59 and 355; its kernel tests were run by hand, since the profile does not find them (T-0086).

**Deliberately not done**
- `try_resize()` still zeroes trivial elements, so a message's bytes are written twice (`docs/repairs/261005/object.md` item 1). Leaving them out needs the measurement that item asks for.
- Reading the maps of a process with more than 43,690 of them answers NoMemory, for the reason the sampler did. It wants a walk in batches, not a larger buffer: T-0081.

**How it was found**
The `Vec` by reading, in the design review of `kernel/`. The sampler by looking, for this change, at every caller whose size comes from user space.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must a full vector construct the new element before it moves the old ones?
2. Why does the size drop before the destructors of the removed elements run?
3. Why can `try_emplace_back()` not take allocation flags, when `try_push_back()` can?
