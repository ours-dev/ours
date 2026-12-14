# cpp-style changes

## Hermetic C++ is a C ABI around a C++ module (2026-11-15)

**Files**
- `.agents/skills/language/modern-cpp-development/SKILL.md` — new "Hermetic C++" requirement, a gotcha line, and the Fuchsia source of the rule

**Symptom**
Latent, cannot be triggered today. A later module can export a C++ type, a mangled name, or a vtable as its stable entry. A caller built against that entry breaks when the C++ layout changes, even though the behavior the caller asked for did not.

**Cause**
The C++ rule file said how to write types inside a module and said nothing about the boundary those types may cross. Two different things were easy to mix up. `hermetic_source_set()` localizes symbols at link time. Hermetic C++, in Fuchsia's "C++ in Zircon", is a language rule: the implementation is C++, and the exported API and ABI are C. A partial link does not make an API C. A C++ class in a header that assembly or another language includes makes the next edit to that class an ABI change.

**Change**
The skill now states the rule, dated 2026-11-15, and points at <https://fuchsia.dev/fuchsia-src/development/languages/c-cpp/cxx>. The outside of a module is C functions, C types, and the C calling convention. Assembly enters through `extern "C"` and a standard-layout record of integers whose offsets are pinned with `static_assert`. The C++ types stay behind that entry. The rejected alternative was to treat `hermetic_source_set()` as the whole rule. That template does not decide what a caller is allowed to name.

**Reference**
Fuchsia, "C++ in Zircon", section "Hermetic C++". The kernel, the vDSO, and a driver are the examples named there. No single function: the rule is the shape of the module boundary.

**Verification**
The skill text was read back. No build: the change is the rule.

**Deliberately not done**
No in-tree module is cited as the example of the rule, because none was checked against it: an earlier draft named a RISC-V trap frame in `kernel/arch/riscv/kernel/`, and that directory holds only a `BUILD.gn`.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a change to a C++ class inside the module leave an already-built caller valid?
- What is allowed to appear in the signature of a function that assembly calls?
- Why does running the sources through `hermetic_source_set()` not by itself satisfy this rule?
