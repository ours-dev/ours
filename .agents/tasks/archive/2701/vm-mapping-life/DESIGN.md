# vm-mapping-life: a mapping is published whole, gives back what is unmapped, and takes its caching from its object

**Date**: 2027-01-01
**Status**: Implemented

## Problem

Ticket T-0073. Four faults in `VmMapping` and `VmObject`:

- The cache attribute of a device's memory travelled as a permission bit, put in by `VmaDispatcher::map()`. `protect()` replaced the record of it, and the next widening fault mapped the device cached.
- Unmapping part of a mapping only marked that part as without permission. The addresses stayed taken, and a `protect()` over them brought the pages back.
- `map_vmo()` published the mapping and then filled it in a second step under the address space's lock. A page that a source had yet to supply answered ShouldWait to the caller, and a destroyed mapping freed its object under that lock.
- `VmObject` had 23 virtual functions, most of them answers of "not supported", and a reference to a lock that its derived class had not constructed yet.

## Goals and non-goals

- One owner of the cache attribute: the object. One owner of the permissions: the mapping.
- The addresses a mapping holds are exactly the ones it maps.
- A caller sees a mapping whole or not at all.
- Not a goal: page table types beyond cached and uncached; `vma_protect` as a system call.

## Design

**Caching.** `CachePolicy` is a field of `VmObject`, refused a change once a mapping exists. A physical object is made with one; a paged object is Cached. `VmMapping` adds the object's flags to the permissions wherever it writes an entry. An access flag word that carries the cache bit is InvArgs.

**State × operation** of a mapping, each change under the address space's exclusive lock:

| State | fault | `unmap()`, `protect()` | `map_vmo()` over it | population | destroy |
|---|---|---|---|---|---|
| Inactive | NotFound | BadState, or nothing there | free | stops with BadState | BadState |
| Publishing | NotFound | BadState for the whole call | AlreadyExists | installs; Active, or Inactive on failure | Inactive |
| Active | resolved | done; Sealed is AccessDenied | AlreadyExists | - | Inactive |

Population runs without the address space's lock. It installs under a lock of the object, the pages' lock of a paged one and the list lock of a physical one, after it has looked at the state there; destroy makes the mapping Inactive under both before it clears the entries. Nothing is installed after the clearing.

**Unmapping a part.** With `first` the pages kept before the range and `after` the ones behind it:

| first | after | what happens |
|---|---|---|
| 0 | 0 | the mapping is destroyed |
| 0 | > 0 | the base and the object offset move up |
| > 0 | 0 | the size shrinks |
| > 0 | > 0 | a second mapping, made and put into the area's set first, takes the part behind |

Only the last allocates, and all of it before the page tables change. A range with such a hole lies inside one mapping, so a failure leaves the whole call without effect. Moving a base keeps the order of the set, so the tree recomputes its gaps in place.

**Locks.** Address space, then the pages' lock of a paged object, then the object's list lock, then the page tables'. The list lock belongs to `VmObject` and guards the list of mappings; base, size, offset, permissions and state of a mapping are written under the address space's lock and both of the object's, and read under any of them. The pages' lock is needed although the list lock guards the walk: an operation on the pages clears entries first and invalidates TLBs at its end, both under the pages' lock, so an unmap that took only the list lock could return while another CPU still uses an old entry. Pages have the lock of their `VmCowPages`, which the base class does not know.

**Last references.** `destroy()` hands each mapping's object to a `RetiredMappings` that the caller declares ahead of its guard. It lets go of them after the lock.

**VmObject** keeps the type, size, name, koid, cache policy and the list of mappings, with no virtual function but the destructor. What only pages can do is on `VmObjectPaged`, and `VmoDispatcher` chooses in one place.

## Alternatives considered

- The cache bit kept in `ProtectionRanges`, with `protect()` carrying it over. Two owners of one fact, and a new mapping could still contradict another of the same memory.
- A hole as a region without permission that `protect()` skips. The addresses stay taken.
- A fault waits for a mapping that is being published. The program has not been told of the address yet, so there is nothing it may expect there.
- One lock for the pages and the list, as before. The base class then needs a lock that its derived class owns, and the analysis has to be told that two names are one lock.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

Suites `VmMapping`, `PageSource`, `VmaPhysical`, `VmaPhys` and `VmaSeal`, the host tests of `ProtectionRanges` and of the B-tree, and the shell's `check_vma_unmap()`. See the change record.

## Open questions

None.
