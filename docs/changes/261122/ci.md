# ci changes

## macOS host executables link the compiler's own static libc++, so CI runs on macos-15 again (2026-11-22)

**Files**
- `build/prebuilt.json` — the macOS LLVM source also keeps `lib/libc++.a` and `lib/libc++abi.a`.
- `build/config/compiler/clang.gni` — `mac_host_libcxx_archives`: the two archives beside whichever clang `clang_tool_dir` names.
- `build/config/BUILD.gn` — new config `mac_host_libcxx`: `-nostdlib++`, `-Wl,-no_exported_symbols`, and the archives as `libs`.
- `build/config/BUILDCONFIG.gn` — host executables (not shared libraries) get `mac_host_libcxx`.
- `.github/workflows/ci.yaml` — `runs-on: macos-15` instead of `macos-26`.
- `.agents/skills/verify/SKILL.md` — the CI section says why `macos-15` works and how to spot a tool built without the archives.
- `docs/repairs/261117/ci.md` — deleted; this was its last item.

**Symptom**
On a macOS 15 runner the host link of `obit` failed with `Undefined symbols: std::__1::__hash_memory(void const*, unsigned long)` (run 44227709852, 2026-11-18). CI had moved to `macos-26` to get past it, and every host tool on the user's Mac depended on `/usr/lib/libc++.1.dylib`.

**Cause**
Two halves of the C++ standard library came from different releases. The clang driver compiles host C++ against the libc++ headers beside it (`prebuilt/clang/llvm-23/include/c++/v1`, LLVM 23) but links `-lc++` from the SDK, which is the system's libc++, as old as the macOS. Headers decide which functions are inline and which live in the library; LLVM 21 moved `std::__hash_memory` (the string hash behind every `unordered_map<std::string, ...>`) out of line, so LLVM 23's headers emit a call to it, and only a system libc++ from macOS 26 on defines it. Apple's own toolchain avoids this with availability annotations that make headers fall back to the inline body on an older deployment target, but the upstream release ships `__config_site` with `_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0`, so nothing guards the call. Each later libc++ that moves something out of line would have raised the floor again, silently.

The first fix, linking the release's `libc++.a` instead, built and then crashed: `obit pack` aborted with `malloc: pointer being freed was not allocated`, in `std::locale::~locale()` of `libc++.1.dylib`, called from `std::ofstream`'s destructor in `obit`. The executable had no `libc++.1.dylib` in `otool -L`, yet the system copy was running. System libraries load `libc++.1.dylib` into every process regardless, and Mach-O has weak-definition coalescing: an exported weak symbol (every inline function and template instantiation, such as `basic_filebuf<char>::imbue`) is bound at load time to the first definition dyld finds among all loaded images, so `dyld_info -fixups` showed 694 `weak-def-coalesce` binds in `obit`. Some of `obit`'s virtual functions went to the system's copy, which then freed a locale that `obit`'s static copy had allocated. Two runtimes in one process must share nothing, and an executable that exports its weak definitions shares them by design.

**Change**
The archives come from the same release as the headers, found beside the compiler the build uses, so the pair cannot drift:

```text
mac_host_libcxx_archives = [ "<clang_tool_dir>/../lib/libc++.a", "<clang_tool_dir>/../lib/libc++abi.a" ]
```

and host executables link them in place of `-lc++`, exporting nothing:

```text
config("mac_host_libcxx") {
  ldflags = [ "-nostdlib++", "-Wl,-no_exported_symbols" ]
  libs = mac_host_libcxx_archives
}
```

`-no_exported_symbols` empties the executable's export trie, so its weak definitions are no longer candidates for coalescing and the linker binds every reference inside the executable. The config goes on executables only: a shared library exists to export, and none is built for the host today.

Rejected: the SDK's libc++ headers for host compiles (an older libc++, lacking C++23 library features the host code may use); turning vendor availability annotations on in the release's `__config_site` (editing vendored headers, unsupported outside Apple's builds); `-Wl,-load_hidden,<archive>` instead of `-no_exported_symbols` (it hides the archive's own symbols, but the template instantiations compiled into the tool's own objects stay exported and still coalesce); staying on `macos-26` (hides the dependency until the next out-of-line move).

**Reference**
None, this project's own design. Chromium makes the same choice for the same reason: it builds its own libc++ and links it statically into every host and target binary (`use_custom_libcxx = true`, `//buildtools/third_party/libc++`).

**Verification**
- `verify` in a fresh `out/libcxx.x86`: build ok, dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required), host-tests PASS (185).
- Every one of the 192 Mach-O executables under `out/libcxx.x86/host`: `otool -L` lists `libSystem` only, no `libc++.1.dylib`; `obit` has 0 `weak-def-coalesce` binds (694 before `-no_exported_symbols`).
- `macos-15` runner: see the CI probe recorded with this commit's push; not yet run when this entry was written.

**Deliberately not done**
- Host shared libraries keep the system libc++; there are none today.
- The Linux host (the dev container's llvm-22) is unchanged; its compiler is the distribution's, paired with the distribution's runtime.
- The user's `prebuilt/` predates the manifest and is "foreign" to `fetch_prebuilt.py`, so the two archives were copied into it by hand rather than replacing the tree; every worktree links that one directory.

**How it was found**
The `__hash_memory` link failure on the first macos-15 CI run. The crash of the first fix: the `differential-smoke` and `pack-smoke` build steps reported `obit pack` dying with SIGABRT; `lldb --batch -o run -o bt` gave the backtrace into `libc++.1.dylib`; `nm -m` showed `obit` exporting `ios_base` and `locale` destructors and `dyld_info -fixups` showed the weak-def-coalesce binds.

**The user's prediction**
None

**Three questions you should be able to answer**
- Why can headers and library from two libc++ releases compile cleanly yet fail to link, and why only on an older macOS?
- An executable that links libc++ statically and lists no `libc++.1.dylib` still ran code from it: by what mechanism, and why does `-no_exported_symbols` stop it?
- Why does the config apply to executables but not to shared libraries?

## The static libc++ fix boots and passes its host tests on a macos-15 runner (2026-11-23)

**Files**
- `docs/changes/261122/ci.md` — this entry, the result the entry above left open.
- `docs/repairs/261123/ci.md` — new item: a new branch's first push is checked against `origin/main`.

**Symptom**
None. This entry records the runner result of the change above.

**Cause**
None

**Change**
None. A probe branch, `ci/macos15-libcxx`, carried only ca505d2d and 6a96ebf2, cherry-picked onto the published baseline (4a766e27), to a real `macos-15` runner.

**Reference**
None, this project's own tooling.

**Verification**
- Run 45034236775 on `macos-15`: the toolchain fetch with the new pin took 5 min 17 s (cold cache, the manifest changed); the build took 457.5 s, with `obit` and every other host tool linking without `__hash_memory`; dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required); host-tests PASS (185); artifacts PASS (33 files).
- The run is red for a reason that has nothing to do with the fix: `check` judged 3124 files, because a new branch's first push has no "before" commit and `ci.py` then compares with `origin/main`, whose merge base with the baseline is 1387a1a3. Recorded as `docs/repairs/261123/ci.md` item 1.
- `python3 scripts/ci.py check --base origin/baseline/20260824` on the probe commit: 9 files, format-cpp, format-gn, lint-docs and script-tests all PASS.

**Deliberately not done**
- The first-push base is not fixed here; which branch a new branch should be judged against is a policy choice of its own.

**How it was found**
`gh run view 45034236775 --log-failed`, then the `check: 3124 file(s) changed since 1387a1a39ef9` line.

**The user's prediction**
None

**Three questions you should be able to answer**
- Why did a push that changed nine files get checked as if it changed 3124?
- Which part of the run proves the libc++ fix, and which part says nothing about it?
- Why does a probe branch carry cherry-picks onto the published baseline rather than the local branch tip?
