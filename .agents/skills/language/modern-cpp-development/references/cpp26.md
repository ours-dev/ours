# Newest form first

Where a newer C++ feature does the same job as an older technique, write the
newer one, and replace the older one when you refactor the code around it (the
user's rule, 2027-01-01). C++26 is the ceiling; what the compiler in
`prebuilt/` accepts is the limit.

This file is about spelling: the same technique, written newer. Which technique
a situation asks for is in [techniques.md](techniques.md).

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

Measured on 2027-01-01 with the kernel's own flags and `prebuilt/clang/llvm-23`
(23.1.0-rc3, its libc++). After a toolchain update, measure the two lower
groups again.

**Use freely**

| Feature                                                      | Since |
|--------------------------------------------------------------|-------|
| concepts, `requires`, template lambdas, `<=>`, `constinit`   | C++20 |
| explicit object parameter (`this auto &self`), `if consteval`, `static operator()`, `auto(x)` | C++23 |
| pack indexing, `Types...[0]` and `args...[0]`                | C++26 |
| a structured binding that is a pack, `auto const &[... part]`, inside a template | C++26 |
| a structured binding as a condition, and a `constexpr` one   | C++26 |
| `template for` over a brace list, tuple, array or struct     | C++26 |
| placeholder `_`, `= delete("reason")`, a computed `static_assert` message, `friend Types...` | C++26 |
| `constexpr` placement new and cast from `void *`, `#embed`   | C++26 |
| `views::zip`, `enumerate`, `adjacent`, `chunk_by`, `stride`, `concat`; `ranges::contains`, `fold_left`, algorithms with a projection | C++20 to 26 |
| `std::span`, `std::mdspan`, `std::atomic_ref`, `std::bit_cast`, `std::byteswap`, `std::bind_front<f>`, `std::forward_like`, `<stdckdint.h>`, `std::saturating_add` | C++20 to 26 |
| `[[clang::lifetimebound]]`, `[[clang::lifetime_capture_by_this]]`, `[[clang::noescape]]`, `[[nodiscard("reason")]]` on a constructor | clang |

**Half there**

- `template for` over a range (`std::array` as a `constexpr` variable,
  `views::iota`) stops with "iterating expansion statements are not yet
  supported". Expand a brace list instead. The compiler defines no feature macro
  for `template for`.
- `template for` directly over `std::make_index_sequence<N>{}` fails. Bind the
  indices first: `constexpr auto [... INDEX] = std::make_index_sequence<N>{};`.
- A concept as a template argument (`template <template <typename> concept C>`)
  compiles, but no feature macro announces it. Ask before the first use.

**Not there.** Do not write it, and do not prepare for it.

| Missing                                    | What stays until it arrives             |
|--------------------------------------------|-----------------------------------------|
| reflection (`^^T`, `<meta>`)               | `to_string()` switches, `gktl::TypeName`, `USTL_ENABLE_ENUM_BITMASK`, the hook macros |
| contracts (`pre`, `post`)                  | `ASSERT`, `DEBUG_ASSERT`                |
| `std::function_ref`, `move_only_function`  | `ustl::function::Function`, a constrained template parameter |
| `views::chunk`, `std::generator`           | `views::chunk_by`, `views::stride`; the coroutine types in `svc_coro` |
| `<experimental/scope>`                     | `gktl::defer`                           |
| `std::is_layout_compatible`                | `sizeof` and `offsetof` in a `static_assert` |
| `std::inplace_vector`                      | `StaticVec` in `ustl`                   |
| `std::start_lifetime_as`                   | `reinterpret_cast` with its reason      |
| `atomic::fetch_max` and `fetch_min`        | the compare-exchange loop               |
| `<hazard_pointer>`, `<rcu>`                | the kernel's own RCU                    |
| trivial unions                             | a constructor and destructor spelled out |

`std::add_sat` was renamed `std::saturating_add`; only the new name is there.
`__cpp_trivial_relocatability` is defined, but the feature was taken out of
C++26. Do not use it.

Having a `std::` type does not change the vocabulary: `ustl::Result` and
`ustl::Option` stay, not `std::expected` and `std::optional`. See
[vocabulary.md](vocabulary.md).

## The replacements

| Old                                            | New                                     |
|------------------------------------------------|-----------------------------------------|
| `typedef`                                      | `using`                                 |
| `enable_if`, SFINAE in a signature             | `requires`                              |
| `void_t` partial specialisation                | the specialisation constrained by `requires` |
| `struct IsX: std::true_type` read as `::value` | `inline constexpr bool`, or a `concept` |
| tag dispatch, an overload per case             | `if constexpr`                          |
| `ALWAYS_FALSE<T>` in a `static_assert`         | `static_assert(false, "...")`           |
| `Head, Tail...` recursion to reach the Nth     | `Types...[N]`                           |
| `Head, Tail...` recursion to find one          | a `consteval` index, then `Types...[index]` |
| recursion or a comma fold that runs statements | `template for`                          |
| a helper taking `index_sequence<I...>`         | a structured binding pack               |
| CRTP used only to reach the derived members    | `this auto &self` (read the next section) |
| a `const` and a non-`const` copy of one body   | one `this auto &self` function          |
| `const_cast` to share those two bodies         | the same                                |
| a hand-written `operator!=`                    | `operator==` alone                      |
| four ordering operators                        | `operator<=>`, defaulted if it can be   |
| `= delete` with a comment that says why        | `= delete("why")`                       |
| a macro or base that only deletes the copies   | the two deleted functions               |
| a stateless functor's `operator() const`       | `static operator()`                     |
| a recursive lambda through `Function`          | `[](this auto const &self, ...)`        |
| `__builtin_add_overflow` on plain integers     | `ckd_add` from `<stdckdint.h>`          |
| `ustl::move`, `ustl::forward`, `ustl::traits::` aliases of `std` | the `std` name        |
| a counter beside a range-for                   | `std::views::enumerate`                 |
| an index loop over two sequences               | `std::views::zip`                       |

Left alone: a plain fold (`(f(args) && ...)`), which is shorter than what would
replace it, and a comma fold of one call.

### Traits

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
specialisation a type:

```cpp
template <typename T, typename... Candidates>
concept OneOf = (std::same_as<T, Candidates> || ...);

template <typename T>
concept WireObject = OneOf<T, Elf32Ehdr, Elf32Phdr, Elf32Shdr>;
```

Keep the specialisable form where other files add members to the set.

### Walking a pack

`template for` repeats its body for each element when the template is compiled.
`return`, `break` and `continue` work in it, and an empty pack runs nothing. To
walk types, wrap each in an empty tag. A `constexpr` loop variable is a
constant, so `.clang-tidy` wants it in `SCREAMING_SNAKE_CASE`:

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

A pack does not have to be a template parameter of its own helper:

```cpp
template <typename... Matchers>
constexpr auto matches_all(std::tuple<Matchers...> const &matchers, int const actual) -> bool {
    auto const &[... matcher] = matchers;
    return (matcher.matches(actual) && ...);
}
```

Finding a type is a search over values, then one index:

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
using ConcreteOf = typename Entries...[index_of<Wanted, Entries...>()] ::Concrete;
```

## CRTP or an explicit object parameter

An explicit object parameter takes the type of the expression the function was
called on. So the base needs no template parameter when it only reads members of
the derived object:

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

Keep CRTP when any of these is true. Each breaks the replacement, some of them
without a diagnostic.

1. **The call starts from the base.** `static_cast<Derived *>(this)` works
   through a `Base *`; `self` would be the base. `server::ProtocolServer` is
   called back through a pointer to itself, so it stays.
1. **The base has something for each derived type**: a static member, a per-CPU
   slot, a registration (`mm::CpuLocal::Current<T>`, `AutoCommand` in the `obi`
   tool).
1. **A static function or a type needs the derived type.** There is no object to
   deduce it from: `RegisterLayout::from_value()`, `SysReg::read()`,
   `ustl::RefCounted`, whose pointers name `T`.
1. **The empty base would appear twice.** `Base<A>` and `Base<B>` are two types;
   one plain base is one type, and two subobjects of one type may not share an
   address. An object whose first member has the same empty base grew from 4
   bytes to 8. Pin the size with a `static_assert` before the change.
1. **Something takes the member's address.** `&T::f` becomes a pointer to
   function, not a pointer to member, which breaks `gktl`'s vtable packer and
   any comparison of `decltype(&T::f)`.

Replacing a CRTP base does not need the question that a new base class needs:
the base was there. Do not add one where there was none.

## Explicit object parameters and locks

`-Wthread-safety` follows `self.m_x`, with two things to know:

- The annotation goes in front of the function and names the lock through
  `self`. After the parameter list it does not parse, and after the return type
  the compiler refuses it as ignored.
- A function that touches guarded state and has no annotation is still refused,
  as an ordinary member is.

```cpp
TA_REQUIRES(self.m_lock)
auto waiters(this auto &self) -> auto & {
    return self.m_waiters;
}
```

## One body for const and non-const

Ask in this order:

1. **Do both return the same type?** Then the `const` one alone is enough.
   Delete the other.
1. **Does the body do something, and do the results differ by `const` alone?**
   Write one function. `ustl::traits::ConstLike` gives its return type the
   `const` of the object:

   ```cpp
   [[nodiscard]]
   auto find_slot(this auto &self, std::string_view const suite)
       -> ustl::traits::ConstLike<decltype(self), Slot> * {
       for (auto i = usize{0}; i < self.m_count; ++i) {
           if (self.m_slots[i].suite == suite) {
               return &self.m_slots[i];
           }
       }
       return nullptr;
   }
   ```

1. **Otherwise leave the pair.** These stay:
   - a lone `return`, where the two signatures say more than the merged one
     saves;
   - two class types, `Iter` and `IterMut`;
   - a body defined outside the class: the merged function is a template;
   - one of a set with a `&&` overload (`Option::value()`, `Result::error()`);
   - a caller that uses a temporary: `this auto &self` does not bind to one,
     where the `const` overload does.

A member that is a pointer or a span does not pass on the object's `const`. A
merged function that returns `auto &` through it hands out a mutable `T` from a
`const` object, without a diagnostic. Name the return type with `ConstLike`.

Pin both results first: a `static_assert` on the type that a `const` and a
non-`const` object get.

## Doing a replacement

1. Name the old technique and the row above. One technique in one library is one
   commit. Nothing else changes in it: not names, not behaviour.
1. Pin what must not change first: a `static_assert` on size and offsets, and a
   test that runs the code if none does.
1. Replace every site in that scope, then delete the old helper once `git grep`
   finds no user. Two ways of doing one thing is worse than either.
1. Where the code is on a hot path, compare the disassembly of one function
   before and after.
1. Run `cpp-write-and-verify`, then `verify` for anything the kernel links.
1. Report what you left and which condition it failed.
