# Newest form first

Where a newer C++ feature does the same job as an older technique, write the
newer one, and replace the older one when you refactor the code around it (the
user's rule, 2027-01-01). C++26 is the ceiling; what the compiler in
`prebuilt/` accepts is the limit.

This file is about compiler capability and spelling: what Clang 23 supports and
which newer form replaces each older idiom. Which design technique answers a
given rule is in [techniques.md](techniques.md); object lifetime, ABI and
Clang safety checks are in [memory-abi-and-safety.md](memory-abi-and-safety.md).

## What "the same job" means

Replace only when all of these hold. If one fails, the old form stays, and the
reason is worth a comment beside it if a reader would try again.

1. The same misuse still fails to compile, with a message at least as clear.
1. The same layout: `sizeof`, offsets, and whether empty bases take no space.
1. The same machine code on a path where it matters, read with `llvm-objdump`
   (principle 6 of the skill).
1. The same lock checking: `-Wthread-safety` still refuses the unlocked access.
1. The same callers: nothing outside the type has to change.

A change that fails the last one is a redesign of an interface. Propose it
apart from the replacement.

## What this compiler has

Verified on 2027-01-01 with the kernel's freestanding flags and
`prebuilt/clang/llvm-23` (`23.1.0-rc3`, its libc++). After any toolchain
update, re-run the probe script to catch drift before editing this table:

```bash
python3 .agents/skills/language/modern-cpp-development/scripts/probe_cpp26.py
```

**Use freely**

| Feature                                                      | Since |
|--------------------------------------------------------------|-------|
| concepts, `requires`, template lambdas, `<=>`, `constinit`, `using enum`, `explicit(bool)`, `[[likely]]`/`[[unlikely]]`, destroying `operator delete` | C++20 |
| conditionally trivial special members (P0848: `requires` on `= default` dtor/copy/move) | C++20 |
| explicit object parameter (`this auto &&self`, `this Self self`), `if consteval`, `static operator()`, `static operator[]`, multidimensional `operator[](i, j)`, `auto(x)`, `0uz`/`1z`, `[[assume(...)]]`, range-for temporary lifetime extension | C++23 |
| pack indexing for types (`Types...[0]`) and values (`args...[0]`) | C++26 |
| structured binding pack (`auto const &[... part]`, including over `std::make_index_sequence<N>{}`), structured binding as condition, `constexpr` structured binding | C++26 |
| `template for` over a brace list, `std::tuple`, C-style array (`T[N]`), or aggregate struct | C++26 |
| multiple placeholder `_` variables per scope, `= delete("reason")`, computed `static_assert(cond, sv)`, `friend Types...`, `[[indeterminate]]`, `#embed` | C++26 |
| `constexpr` cast from `void *`, `constexpr` placement new into same-type, `std::allocator`, or active `union` storage | C++26 |
| `<bit>` (`bit_cast`, `byteswap`, `has_single_bit`, `bit_ceil`, `bit_floor`, `bit_width`, `countl_zero`, `countr_zero`, `popcount`, `rotl`, `rotr`, `std::endian`) | C++20 to 23 |
| safe integer comparisons (`std::cmp_less`, `cmp_greater`, `in_range`), `<stdckdint.h>` (`ckd_add`/`sub`/`mul`), full saturation arithmetic (`saturating_add`/`sub`/`mul`/`div`/`cast`) | C++20 to 26 |
| `std::cw<V>` (`<utility>` constant wrapper), `std::is_implicit_lifetime_v`, `std::is_within_lifetime`, `std::is_sufficiently_aligned`, `std::launder`, `std::assume_aligned`, `std::unreachable`, `std::source_location`, `std::hardware_destructive_interference_size` | C++20 to 26 |
| `std::span`, `std::mdspan` + `std::aligned_accessor`, `std::atomic_ref<T>` (mutable `T`, `.address()`), `std::bind_front<f>`, `std::forward_like`, `constexpr` `std::to_chars`/`from_chars` | C++20 to 26 |
| `views::zip`, `enumerate`, `adjacent`, `pairwise`, `chunk_by`, `stride`, `concat`, `indices`; `ranges::contains`, `fold_left`, `starts_with`, `ends_with`, `find_last`, algorithms with projections | C++20 to 26 |
| `[[clang::lifetimebound]]`, `[[clang::lifetime_capture_by_this]]`, `[[clang::noescape]]`, `[[clang::trivial_abi]]`, `[[clang::musttail]]`, `[[clang::no_destroy]]`, `[[clang::reinitializes]]`, `[[gsl::Owner]]`, `[[gsl::Pointer]]`, `[[nodiscard("reason")]]` on constructors, `-Wlifetime-safety` | clang |

**Half there**

- **`template for` over ranges and `std::array`:** native C arrays (`int a[3]`)
  work, including `static constexpr` arrays. `std::array` (even non-`constexpr`)
  and ranges such as `views::iota` fail with `iterating expansion statements
  are not yet supported`. Expand a brace list or C array instead. Clang defines
  no feature macro for `template for`.
- **`template for` over `std::make_index_sequence<N>{}`:** `template for (auto
  I : std::make_index_sequence<N>{})` compiles, but `I` is not a constant
  expression (cannot be used as a template argument), and `constexpr auto I`
  fails to compile. Bind a pack first:
  `constexpr auto [... INDEX] = std::make_index_sequence<N>{};`.
- **`constexpr` placement new:** P2747R2 works on same-type storage,
  `std::allocator` storage, or a `union` member. Placement new into an
  `unsigned char` or `std::byte` buffer is not a constant expression and fails
  at compile time.
- **`std::atomic_ref<T const>`:** `__cpp_lib_atomic_ref` is `202603L`, yet
  instantiating `std::atomic_ref<T const>` fails inside libc++ 23's
  `__atomic/atomic_ref.h` (`const T *` passed to `T *`). Use mutable `T` until
  libc++ fixes it.
- **Concept template parameters:** `template <template <typename> concept C>`
  compiles, but no feature macro announces it. Ask before the first use.

**Not there.** Do not write it, and do not prepare for it.

| Missing                                    | What stays until it arrives             |
|--------------------------------------------|-----------------------------------------|
| reflection (`^^T`, `<meta>`)               | `to_string()` switches, `gktl::TypeName`, `USTL_ENABLE_ENUM_BITMASK`, the hook macros; for aggregates, `template for` over fields |
| contracts (`pre`, `post`)                  | `ASSERT`, `DEBUG_ASSERT`                |
| `std::function_ref`, `move_only_function`  | a non-owning `FunctionRef` view for sync callbacks, `ustl::function::Function` for stored ones, or a constrained template parameter |
| `views::chunk`, `std::generator`           | `views::chunk_by`, `views::stride`; the coroutine types in `svc_coro` |
| `<experimental/scope>`                     | `gktl::defer`                           |
| `std::is_layout_compatible`                | `sizeof` and `offsetof` in a `static_assert` |
| `std::inplace_vector`                      | `StaticVec` in `ustl`                   |
| `std::start_lifetime_as`                   | `ustl::mem::start_lifetime_as` and `start_lifetime_as_array` (`ustl/mem/lifetime.hpp`) |
| `atomic::fetch_max` and `fetch_min`        | a compare-exchange loop                 |
| `<hazard_pointer>`, `<rcu>`                | the kernel's own RCU                    |
| trivial unions                             | a constructor and destructor spelled out |

Notes on standard renames and removals:
- `std::add_sat` was renamed `std::saturating_add`; only the `saturating_*`
  names exist.
- `__cpp_trivial_relocatability` is defined by Clang 23, but the feature was
  removed from C++26. Do not use it.
- `std::memory_order_consume` was deprecated/removed in C++26; use `acquire` or
  the kernel's RCU primitives.

Having a `std::` type does not change the vocabulary: `ustl::Result`,
`ustl::Option`, and `ustl::Box` stay, not `std::expected`, `std::optional`, or
`std::unique_ptr`. See [vocabulary.md](vocabulary.md).

## The replacements

| Old                                            | New                                     |
|------------------------------------------------|-----------------------------------------|
| `typedef`                                      | `using`                                 |
| `enable_if`, SFINAE in a signature             | `requires`                              |
| `void_t` partial specialisation                | the specialisation constrained by `requires` |
| `struct IsX: std::true_type` read as `::value` | `inline constexpr bool`, or a `concept` |
| `std::integral_constant<T, V>` / `OptionTag<V>` | `std::cw<V>` (`<utility>`)              |
| tag dispatch, an overload per case             | `if constexpr` or concept subsumption   |
| `ALWAYS_FALSE<T>` in a `static_assert`         | `static_assert(false, "...")`           |
| `Head, Tail...` recursion to reach the Nth     | `Types...[N]` or `args...[N]`           |
| `Head, Tail...` recursion to find one          | a `consteval` index, then `Types...[index]` |
| recursion or a comma fold that runs statements | `template for`                          |
| a helper taking `index_sequence<I...>`         | `constexpr auto [... I] = std::make_index_sequence<N>{};` |
| base-class SFINAE hack for trivial special members | P0848 `requires`-constrained `= default` dtor/copy/move |
| CRTP used only to reach the derived members    | `this auto &&self` (read the CRTP section below) |
| `&` / `const &` / `&&` / `const &&` clones     | one `this auto &&self` with `std::forward_like` |
| `const_cast` to share `const` and mutable bodies | one `this auto &self` with `ConstLike`  |
| a hand-written `operator!=`                    | `operator==` alone                      |
| four ordering operators                        | `operator<=>`, defaulted if it can be   |
| `= delete` with a comment that says why        | `= delete("why")`                       |
| a macro or base that only deletes the copies   | the two deleted functions               |
| a stateless functor's `operator() const`       | `static operator()`                     |
| a recursive lambda through `Function`          | `[](this auto const &self, ...)`        |
| `__builtin_add_overflow` on plain integers     | `ckd_add` from `<stdckdint.h>`          |
| hand-written clamping arithmetic               | `std::saturating_add`/`sub`/`mul`/`div`/`cast` |
| `__builtin_clz`/`ctz`/`popcount`, bit-twiddling | `<bit>` (`countl_zero`, `bit_ceil`, `has_single_bit`, `popcount`) |
| mixed signed/unsigned `<` or manual range checks | `std::cmp_less`, `std::in_range<T>`     |
| `__FILE__` / `__LINE__` macro plumbing         | `std::source_location` (`ustl::SourceLocation`) |
| `ustl::move`, `ustl::forward`, `ustl::traits::` aliases of `std` | the `std` name        |
| a counter beside a range-for                   | `std::views::enumerate`                 |
| an index loop over two sequences               | `std::views::zip`                       |
| `0` cast to `usize` (`usize{0}`)               | `0uz` (where `usize` is `std::size_t`)  |

Left alone: a plain fold (`(f(args) && ...)`), which is shorter than what would
replace it, and a comma fold of one call.

## Key C++20 to C++26 idioms

### Traits and concept lists

```cpp
template <typename T>
struct ThreadPolicyOf {
    using Type = LocalPolicy;
};

template <typename T>
    requires requires { typename T::ThreadPolicy; }
struct ThreadPolicyOf<T> {
    using Type = typename T::ThreadPolicy;
};
```

A list of types that share a property is one line to grow, not one
specialisation per type:

```cpp
template <typename T, typename... Candidates>
concept OneOf = (std::same_as<T, Candidates> || ...);

template <typename T>
concept WireObject = OneOf<T, Elf32Ehdr, Elf32Phdr, Elf32Shdr>;
```

Keep the specialisable trait form where other translation units or headers add
members to the set.

### Walking packs, tuples, and structs

`template for` repeats its body for each element when the template is compiled.
`return`, `break` and `continue` work in it, and an empty pack runs nothing. To
walk types, wrap each in `std::type_identity`. A `constexpr` loop variable is a
constant, so `.clang-tidy` expects `SCREAMING_SNAKE_CASE`:

```cpp
template <typename... Concretes>
auto call_hook(u8 const kind, Base &base) -> void {
    u8 candidate = 0;
    template for (constexpr auto TAG: {std::type_identity<Concretes>{}...}) {
        using Concrete = typename decltype(TAG)::type;
        if constexpr (requires(Concrete &object) { object.hook(); }) {
            if (kind == candidate) {
                static_cast<Concrete &>(base).hook();
                return;
            }
        }
        ++candidate;
    }
}
```

This compiled to the same instructions as the recursive `if constexpr` with an
index parameter.

A pack does not need a helper taking `index_sequence<I...>`:

```cpp
template <typename... Matchers>
constexpr auto matches_all(std::tuple<Matchers...> const &matchers, int const actual) -> bool {
    auto const &[... matcher] = matchers;
    return (matcher.matches(actual) && ...);
}
```

`template for` also walks every public member of an aggregate struct directly —
useful for generic hashing, equality, or debug formatting without reflection or
macros:

```cpp
template <typename Aggregate>
    requires std::is_aggregate_v<Aggregate>
constexpr auto hash_fields(Aggregate const &value) -> u64 {
    u64 hash = 14695981039346656037ull;
    template for (auto const &field: value) {
        hash = (hash ^ static_cast<u64>(field)) * 1099511628211ull;
    }
    return hash;
}
```

Finding a type is a search over values, then one pack index:

```cpp
template <ObjectType Wanted, typename... Entries>
consteval auto index_of() -> usize {
    usize index = 0;
    template for (constexpr auto TYPE: {Entries::TYPE...}) {
        if (TYPE == Wanted) {
            return index;
        }
        ++index;
    }
    return sizeof...(Entries);
}

template <ObjectType Wanted, typename... Entries>
    requires(index_of<Wanted, Entries...>() < sizeof...(Entries))
using ConcreteOf = typename Entries...[index_of<Wanted, Entries...>()]::Concrete;
```

Value pack indexing works the same way (`args...[0]`), avoiding recursive
peeling helpers.

### Constant wrappers and computed `static_assert`

`std::cw<V>` (`<utility>`) wraps a compile-time constant in a type whose value
is known to the type system and supports normal operators (`std::cw<4> +
std::cw<8>`). Prefer it over hand-written `OptionTag<V>` or `IntConstant<V>`
when passing compile-time options through function arguments.

C++26 `static_assert` accepts any constant expression with `.data()` and
`.size()` (such as `std::string_view` or a `constexpr` fixed buffer), letting a
compile-time check report the exact offending size, offset, or name:

```cpp
consteval auto layout_error(usize const got, usize const want) -> std::string_view {
    return got > want ? "struct grew past its cache-line budget"
                      : "struct shrank: update the ABI offset table";
}

template <typename T, usize Expected>
consteval auto check_size() -> void {
    static_assert(sizeof(T) == Expected, layout_error(sizeof(T), Expected));
}
```

### Conditionally trivial special members (P0848)

A generic wrapper over a `union` (`Option`, `Result`, `Variant`) should not
give up trivial copyability when its payload types are trivial. Under Itanium
C++ ABI, any user-provided copy constructor, move constructor, or destructor
forces callers to pass and return the type through memory instead of registers;
see
[memory-abi-and-safety.md](memory-abi-and-safety.md#abi-and-register-passing).

With C++20 constrained special members, declare the trivial defaulted overload
and the non-trivial fallback side by side:

```cpp
template <typename T>
class TrivialBox final {
  public:
    constexpr ~TrivialBox()
        requires std::is_trivially_destructible_v<T>
    = default;

    constexpr ~TrivialBox() {
        if (m_present) {
            std::destroy_at(&m_value);
        }
    }

  private:
    union {
        T m_value;
    };
    bool m_present = false;
};

static_assert(std::is_trivially_destructible_v<TrivialBox<u64>>);
```

Apply the same split to copy/move constructors and assignment operators so
`std::is_trivially_copyable_v` holds whenever `T` allows it.

### Safe numerics, bit operations, and `[[indeterminate]]`

Because `build/config/BUILD.gn` suppresses `-Wno-sign-conversion`, mixed
signed/unsigned comparisons silently promote negative signed values to huge
unsigned ones. Reach for the standard freestanding primitives instead of casts:

- **Mixed signed/unsigned comparison:** `std::cmp_less(a, b)`,
  `std::cmp_greater_equal(a, b)`, and `std::in_range<Target>(value)`
  (`<utility>`).
- **Overflow-checked arithmetic:** `ckd_add(&out, a, b)`, `ckd_sub`, `ckd_mul`
  (`<stdckdint.h>`).
- **Clamping arithmetic:** `std::saturating_add`, `saturating_sub`,
  `saturating_mul`, `saturating_div`, `saturating_cast<T>` (`<numeric>`).
- **Bit math:** `std::has_single_bit`, `std::bit_ceil`, `std::bit_floor`,
  `std::bit_width`, `std::countl_zero`, `std::countr_zero`, `std::popcount`,
  `std::rotl`, `std::rotr`, `std::endian` (`<bit>`).
- **Conditional explicit:** `explicit(!std::is_convertible_v<U, T>)` prevents
  accidental implicit conversions in generic wrapper constructors while keeping
  natural conversions implicit.
- **`using enum`:** inside an exhaustive `switch`, `using enum Status;` removes
  repeated qualification without polluting the enclosing scope.
- **`[[indeterminate]]` (C++26):** C++26 defines uninitialized automatic
  storage as erroneous behavior rather than UB (allowing the compiler or
  hardening mode to zero-fill it). For a large stack scratch or DMA staging
  buffer that is immediately overwritten, mark it
  `u8 scratch[512] [[indeterminate]];` so the opt-out is explicit and audible
  in review.

### Optimization hints (`[[assume]]`, `std::unreachable`, `std::assume_aligned`)

- `std::unreachable()` (`<utility>`) marks a control path the compiler cannot
  prove dead (after a full `switch` or verified invariant). Prefer the kernel's
  `unreachable()` (`ours/panic.hpp`) anywhere a violation must trap rather than
  become UB; use `std::unreachable()` only on proven hot paths where a branch
  disassembly shows the trap costs code.
- `[[assume(expr)]]` (C++23) feeds a fact to the optimiser without evaluating
  `expr` at run time. Never put a side effect inside `[[assume(...)]]`, and
  never use it for an untrusted input: a false assumption is instant UB.
- `std::assume_aligned<N>(ptr)` (`<memory>`) promises alignment on a hot loop
  (e.g. page zeroing or SIMD-like word copies); pair it with
  `DEBUG_ASSERT(std::is_sufficiently_aligned<N>(ptr))`.

## CRTP or an explicit object parameter

An explicit object parameter (`this auto &&self`) deduces the type and value
category of the expression the function was called on. When a mixin only reads
or calls members of the derived object, the base needs no template parameter:

```cpp
struct SegmentBase {
    [[nodiscard]]
    constexpr auto va_limit(this auto const &self) noexcept -> usize {
        return self.p_vaddr + self.p_memsz;
    }
};

struct Elf64Phdr: SegmentBase {
    u64 p_vaddr;
    u64 p_memsz;
};
```

For tiny trivially-copyable value types (a view, handle, or index wrapper of
1 to 2 registers), passing the explicit object **by value** (`this Self self`)
avoids taking `this`'s address and keeps the object in registers:

```cpp
struct PageSpan {
    u64 base;
    usize pages;

    [[nodiscard]]
    constexpr auto end(this PageSpan self) noexcept -> u64 {
        return self.base + self.pages * 4096uz;
    }
};
```

Keep CRTP when any of these is true. Each breaks the replacement, some without
a diagnostic.

1. **The call starts from the base.** `static_cast<Derived *>(this)` works
   through a `Base *`; `self` would deduce as `Base`. `server::ProtocolServer`
   is called back through a pointer to itself, so it stays CRTP.
1. **The base owns per-derived state or registration:** a `static` member, a
   per-CPU slot, a registry hook (`mm::CpuLocal::Current<T>`, `AutoCommand`).
1. **A static function, nested type, or hidden friend needs `Derived`.** There
   is no object expression to deduce `Derived` from in
   `RegisterLayout::from_value()`, `SysReg::read()`, `ustl::RefCounted` (whose
   pointers name `T`), or Barton-Nackman `friend` operators injected for
   `Derived` (see [techniques.md](techniques.md#crtp-and-hidden-friends)).
1. **The empty base would appear twice.** `Base<A>` and `Base<B>` are distinct
   types; one plain base is one type, and two subobjects of the same type may
   not share an address. An object whose first member has the same empty base
   grew from 4 bytes to 8. Pin `sizeof` with a `static_assert` before changing.
1. **Something takes the member's address.** `&T::f` becomes a plain function
   pointer, not a pointer-to-member, which breaks `gktl`'s vtable packer and
   any check on `decltype(&T::f)`.

Replacing an existing CRTP base does not need the developer question that a new
base class needs: the base was already there. Do not add a new base class
without asking.

## Explicit object parameters and locks

`-Wthread-safety` follows `self.m_x`, with two rules:

- Place the annotation before the function and name the lock through `self`.
  After the parameter list it does not parse, and after the return type the
  compiler rejects it as ignored.
- An unannotated function that touches guarded state is still refused, just
  like an ordinary member function.

```cpp
TA_REQUIRES(self.m_lock)
auto waiters(this auto &self) -> auto & {
    return self.m_waiters;
}
```

## One body for const, non-const, and rvalue overloads

Ask in this order:

1. **Do both return the same type?** Keep the `const` overload alone and delete
   the mutable one.
1. **Is this a value-owning wrapper with `&`, `const &`, `&&`, and `const &&`
   overloads (`Option::value()`, `Result::error()`)?** Collapse all four into
   one `this auto &&self` function using `std::forward_like<Self>`
   (`<utility>`):

   ```cpp
   template <typename T>
   class Wrapper final {
     public:
       template <typename Self>
       [[nodiscard]]
       constexpr auto value(this Self &&self) noexcept -> decltype(auto) {
           return std::forward_like<Self>(self.m_value);
       }

     private:
       T m_value;
   };
   ```

   `this auto &&self` binds lvalues, `const` lvalues, and temporaries alike,
   and `std::forward_like<Self>` transfers both `const` and value category.
1. **Does a non-trivial body traverse internal storage and differ only by
   `const` on a returned pointer or reference?** Write one `this auto &self`
   function and preserve `const` explicitly with `ustl::traits::ConstLike`:

   ```cpp
   [[nodiscard]]
   auto find_slot(this auto &self, std::string_view const suite)
       -> ustl::traits::ConstLike<decltype(self), Slot> * {
       for (auto i = 0uz; i < self.m_count; ++i) {
           if (self.m_slots[i].suite == suite) {
               return &self.m_slots[i];
           }
       }
       return nullptr;
   }
   ```

   A member that is a pointer or `std::span` does not propagate the enclosing
   object's `const`. Returning `auto &` through a pointer member silently hands
   out a mutable `T &` from a `const` object. Always name the return type with
   `ConstLike` (or `std::forward_like` for direct members) and pin both call
   types with `static_assert`.
1. **Otherwise leave the pair.** These stay separate:
   - a one-line `return m_x;`, where two plain signatures read more clearly
     than a template;
   - two distinct return classes (`Iter` and `IterMut`);
   - a body defined out-of-line in a `.cpp` file (a deducing-`this` function is
     a template and must live in the header);
   - an API where `this auto &self` would reject a temporary that the `const &`
     overload accepts (switch to `this auto &&self` or keep the `const &` pair).

## Doing a replacement

1. Name the old technique and the row above. One technique in one library is
   one commit. Nothing else changes in it: not names, not behaviour.
1. Pin what must not change first: a `static_assert` on size and offsets, and a
   test that runs the code if none does.
1. Replace every site in that scope, then delete the old helper once `git grep`
   finds no user. Two ways of doing one thing is worse than either.
1. Where the code is on a hot path, compare the disassembly of one function
   before and after with `prebuilt/clang/llvm-23/bin/llvm-objdump`.
1. Run `cpp-write-and-verify`, then `verify` for anything the kernel links.
1. Report what you left and which condition it failed.
