# event-ring outstanding repairs

## 1. `uandle_mint` copies a handle that lacks `Rights::Duplicate`

**Severity**
Low: the copy gains no right and keeps the badge, so it is revoked with its source.

**Symptom**
Read from the code, no test written. `uandle_mint(h, Rights::SameRights, 0)` yields a second handle with the rights of `h`, whether or not `h` holds `Duplicate`; `uandle_duplicate(h)` refuses the same with `AccessDenied`.

**Cause**
`EventBroker::grant_cap`, which `mint_handle` calls with one domain for source and destination, requires no right of the source within a domain, and `Capability::attenuate` asks for `Mint` only when the badge is not zero.

**Change**
Require `Rights::Duplicate` for a mint within a process. `.agents/tasks/capability-merge/DESIGN.md` moves mint to the object layer and has to keep this rule.

**Reference**
None, this project's own design.

**Acceptance**
A kernel test: a mint from a handle without `Duplicate` answers `AccessDenied`.

## 2. `uandle_revoke` asks for no right

**Severity**
Low: the holder of a badged handle can end its own badge's session, including the copy the server kept.

**Symptom**
Read from the code, no test written. Any holder of a badged handle may revoke the badge.

**Cause**
`EventBroker::revoke_handle` resolves a badged target with `Rights::None`.

**Change**
Require `Rights::Destroy` on the handle passed to `uandle_revoke`, as decided on 2026-12-22 (D3 of `.agents/tasks/capability-merge/DESIGN.md`).

**Reference**
None, this project's own design.

**Acceptance**
A kernel test: a revoke through a handle without `Destroy` answers `AccessDenied`.
