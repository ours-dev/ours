# ci changes

## .gitmodules no longer declares system/lib/bits (2026-11-21)

**Files**
- `.gitmodules` — removed the `system/lib/bits` section.
- `docs/repairs/261117/ci.md` — removed item 2, now fixed.

**Symptom**
`.gitmodules` named a submodule `system/lib/bits` (`git@github.com:ours-dev/bits.git`) with no gitlink behind it: `git ls-files -s system/lib/bits` printed nothing and the directory did not exist. A clean `--recurse-submodules` clone, as on CI, fetched the six real submodules and silently skipped this one.

**Cause**
`.gitmodules` is only a table of names, paths and URLs; what makes a submodule part of the tree is a gitlink, a mode-160000 entry in the index that pins one commit of the other repository. `git submodule update` walks the gitlinks and looks each one up in `.gitmodules`, so a `.gitmodules` entry with no gitlink is never used and never reported. `bits` lost its gitlink when the Boost cleanup removed it (f7b22de4) while its `.gitmodules` section stayed, so a reader took it for a dependency the build had. Nothing in any GN file refers to it, and `ours-dev/bits` has not been pushed to since 2026-04-16.

**Change**
Before:

```text
[submodule "system/lib/bits"]
	path = system/lib/bits
	url = git@github.com:ours-dev/bits.git
```

After: the section is gone, removed with `git config -f .gitmodules --remove-section submodule.system/lib/bits`. The `ours-dev/bits` repository itself is untouched; bringing it back is `git submodule add`, which writes both halves at once.

**Reference**
None, this project's own design.

**Verification**
- The paths `.gitmodules` declares equal the gitlinks `git ls-files -s` lists: concurrent, lockdep, cxxopt, googletest, lz4, nlohmann_json.
- No code or build file changed, so no build or boot.

**Deliberately not done**
- The SSH URLs of `lockdep` and `concurrent` stay; checkout rewrites them on CI, and every repository is public.

**How it was found**
The clean-clone dry run of the CI task (2026-11-17) fetched six submodules while `.gitmodules` declared seven.

**The user's prediction**
None

**Three questions you should be able to answer**
- What makes a directory a submodule of the tree: its `.gitmodules` entry or its gitlink?
- Why did git never complain about an entry that pointed at nothing?
- What would `git submodule add` write that a hand edit of `.gitmodules` alone would not?
