#!/usr/bin/env python3
"""Probe prebuilt Clang's freestanding C++26 support for the modern-cpp-development handbook.

Run from the repository root after a toolchain update to check whether the
"Use freely", "Half there", and "Not there" tables in references/cpp26.md still
match what the compiler accepts with the kernel's flags.

Usage:
    python3 .agents/skills/language/modern-cpp-development/scripts/probe_cpp26.py
"""

from __future__ import annotations

import argparse
import dataclasses
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[5]
CLANG = ROOT / "prebuilt/clang/llvm-23/bin/clang++"
LIBCXX = ROOT / "prebuilt/clang/llvm-23/include/c++/v1"
LIBC = ROOT / "system/lib/libc/include"
CONFIG_SITE = ROOT / "build/config/clang/include"

BASE_FLAGS = [
    "--target=x86_64-unknown-none-elf",
    f"-I{CONFIG_SITE}",
    "-std=c++2c",
    "-nostdinc++",
    "-isystem",
    str(LIBCXX),
    "-isystem",
    str(LIBC),
    "-ffreestanding",
    "-fno-exceptions",
    "-fno-rtti",
    "-Wall",
    "-Wextra",
    "-Wthread-safety",
    "-fsyntax-only",
    "-x",
    "c++",
    "-",
]


@dataclasses.dataclass(frozen=True)
class Probe:
    name: str
    expected: bool  # True if expected to compile cleanly, False if expected to fail
    code: str
    extra_flags: tuple[str, ...] = ()


PROBES: tuple[Probe, ...] = (
    # --- Core C++20/23/26 language features (expected OK) ---
    Probe(
        "concepts_requires_subsumption",
        True,
        """
        #include <concepts>
        template <typename T> concept A = requires(T t) { t.a(); };
        template <typename T> concept AB = A<T> && requires(T t) { t.b(); };
        template <A T> constexpr int f(T) { return 1; }
        template <AB T> constexpr int f(T) { return 2; }
        struct S { void a(); void b(); };
        static_assert(f(S{}) == 2);
        """,
    ),
    Probe(
        "p0848_conditionally_trivial_special_members",
        True,
        """
        #include <type_traits>
        template <typename T>
        struct Box {
            T v;
            constexpr ~Box() requires std::is_trivially_destructible_v<T> = default;
            constexpr ~Box() {}
        };
        static_assert(std::is_trivially_destructible_v<Box<int>>);
        """,
    ),
    Probe(
        "conditional_explicit",
        True,
        """
        #include <type_traits>
        template <typename T>
        struct Wrap {
            explicit(!std::is_same_v<T, int>) constexpr Wrap(T) {}
        };
        constexpr Wrap<int> a = 1;
        static_assert(!std::is_convertible_v<long, Wrap<long>>);
        """,
    ),
    Probe(
        "using_enum",
        True,
        """
        enum class Color : unsigned char { Red, Green };
        constexpr int f(Color c) {
            using enum Color;
            switch (c) { case Red: return 1; case Green: return 2; }
        }
        static_assert(f(Color::Red) == 1);
        """,
    ),
    Probe(
        "deducing_this_forward_like_and_by_value",
        True,
        """
        #include <type_traits>
        #include <utility>
        struct Holder {
            int x;
            template <typename Self>
            constexpr auto &&get(this Self &&self) {
                return std::forward_like<Self>(self.x);
            }
            constexpr int copy_val(this Holder self) { return self.x; }
        };
        static_assert(std::is_same_v<decltype(Holder{1}.get()), int &&>);
        static_assert(Holder{7}.copy_val() == 7);
        """,
    ),
    Probe(
        "if_consteval_static_call_and_subscript_auto_decay",
        True,
        """
        consteval int ce(int x) { return x + 1; }
        constexpr int f(int x) { if consteval { return ce(x); } else { return x + 2; } }
        struct Table {
            static constexpr int operator()(int a, int b) { return a + b; }
            static constexpr int operator[](int i, int j) { return i * 4 + j; }
        };
        static_assert(f(1) == 2 && Table{}(2, 3) == 5 && Table{}[1, 2] == 6);
        constexpr int g(int const &r) { return auto(r); }
        static_assert(g(9) == 9);
        """,
    ),
    Probe(
        "size_t_literal_suffixes",
        True,
        """
        #include <cstddef>
        #include <type_traits>
        constexpr auto a = 42uz;
        constexpr auto b = 42z;
        static_assert(std::is_same_v<decltype(a), std::size_t const>);
        static_assert(std::is_same_v<decltype(b), std::ptrdiff_t const>);
        """,
    ),
    Probe(
        "pack_indexing_types_and_values",
        True,
        """
        #include <type_traits>
        template <typename... Ts> using Second = Ts...[1];
        static_assert(std::is_same_v<Second<int, long, char>, long>);
        template <typename... Ts> constexpr auto second(Ts... xs) { return xs...[1]; }
        static_assert(second(10, 20, 30) == 20);
        """,
    ),
    Probe(
        "structured_binding_pack_and_condition_and_index_seq",
        True,
        """
        #include <utility>
        template <int N> constexpr int sum_idx() {
            constexpr auto [...I] = std::make_index_sequence<N>{};
            return (I + ...);
        }
        static_assert(sum_idx<4>() == 6);
        struct Pair { int a; int b; explicit constexpr operator bool() const { return a != 0; } };
        constexpr int cond(Pair p) { if (auto [a, b] = p) return a + b; return 0; }
        static_assert(cond({1, 2}) == 3);
        """,
    ),
    Probe(
        "template_for_brace_tuple_c_array_struct",
        True,
        """
        #include <tuple>
        struct Pt { int x; int y; };
        constexpr int f() {
            int sum = 0;
            template for (constexpr int V : {1, 2}) sum += V;
            constexpr std::tuple<int, int> T{3, 4};
            template for (auto x : T) sum += x;
            static constexpr int A[2] = {5, 6};
            template for (constexpr auto x : A) sum += x;
            Pt pt{7, 8};
            template for (auto x : pt) sum += x;
            return sum;
        }
        static_assert(f() == 36);
        """,
    ),
    Probe(
        "placeholder_multi_delete_reason_computed_static_assert_variadic_friend",
        True,
        """
        #include <string_view>
        constexpr std::string_view msg() { return "checked"; }
        static_assert(true, msg());
        template <typename... Owners> class Key { friend Owners...; constexpr Key() {} };
        struct NoCopy { NoCopy(NoCopy const &) = delete("non-copyable"); };
        void f() { int _ = 1; int _ = 2; }
        """,
    ),
    Probe(
        "constexpr_void_cast_and_same_type_placement_new",
        True,
        """
        #include <new>
        constexpr int f() {
            int x = 1;
            void *vp = &x;
            ::new (vp) int(42);
            return *static_cast<int *>(vp);
        }
        static_assert(f() == 42);
        """,
    ),
    Probe(
        "assume_indeterminate_unreachable_embed",
        True,
        """
        #include <utility>
        #ifndef __has_embed
        #error missing #embed
        #endif
        int f(int x) {
            int scratch[8] [[indeterminate]];
            scratch[0] = x;
            [[assume(x >= 0)]];
            if (x < 0) std::unreachable();
            return scratch[0];
        }
        """,
    ),
    Probe(
        "destroying_delete",
        True,
        """
        #include <new>
        struct VarObj { void operator delete(VarObj *, std::destroying_delete_t) {} };
        """,
    ),
    Probe(
        "range_for_temporary_lifetime_extension",
        True,
        """
        struct Buf { int a[2]{1, 2}; };
        Buf make() { return {}; }
        int f() { int s = 0; for (int x : make().a) s += x; return s; }
        """,
    ),
    # --- Freestanding C++20/23/26 library features (expected OK) ---
    Probe(
        "std_cw_constant_wrapper",
        True,
        """
        #include <utility>
        constexpr auto x = std::cw<40> + std::cw<2>;
        static_assert(x == 42);
        """,
    ),
    Probe(
        "std_lifetime_and_alignment_traits",
        True,
        """
        #include <memory>
        #include <type_traits>
        struct Pod { int x; };
        static_assert(std::is_implicit_lifetime_v<Pod>);
        union U { int a; float b; };
        consteval bool active() {
            U u{};
            std::construct_at(&u.a, 1);
            return std::is_within_lifetime(&u.a) && !std::is_within_lifetime(&u.b);
        }
        static_assert(active());
        bool aligned(void *p) { return std::is_sufficiently_aligned<8>(p); }
        """,
    ),
    Probe(
        "std_bit_saturation_safe_cmp_ckdint",
        True,
        """
        #include <bit>
        #include <numeric>
        #include <stdckdint.h>
        #include <utility>
        static_assert(std::has_single_bit(8u) && std::bit_width(8u) == 4 && std::popcount(7u) == 3);
        static_assert(std::cmp_less(-1, 1u) && std::in_range<unsigned char>(255));
        static_assert(std::saturating_add(250u, 10u) == 260u);
        static_assert(std::saturating_sub(3u, 10u) == 0u);
        static_assert(std::saturating_cast<unsigned char>(300u) == 255);
        bool add_ovf(unsigned a, unsigned b, unsigned *out) { return ckd_add(out, a, b); }
        """,
    ),
    Probe(
        "std_ranges_and_views",
        True,
        """
        #include <algorithm>
        #include <array>
        #include <ranges>
        constexpr int f() {
            std::array a{1, 2, 3};
            std::array b{4, 5, 6};
            int s = 0;
            for (auto [i, v] : std::views::enumerate(a)) s += static_cast<int>(i) + v;
            for (auto [x, y] : std::views::zip(a, b)) s += x + y;
            for (auto [x, y] : a | std::views::adjacent<2>) s += x + y;
            for (auto x : a | std::views::stride(2)) s += x;
            for (auto x : std::views::concat(a, b)) s += x;
            for (auto i : std::views::indices(3)) s += i;
            for (auto run : a | std::views::chunk_by([](int l, int r) { return l + 1 == r; })) {
                s += static_cast<int>(run.size());
            }
            return s + (std::ranges::contains(a, 2) ? 1 : 0);
        }
        static_assert(f() > 0);
        """,
    ),
    Probe(
        "std_mdspan_aligned_accessor_and_charconv_and_source_location",
        True,
        """
        #include <charconv>
        #include <mdspan>
        #include <new>
        #include <source_location>
        int read2d(int *p) {
            std::mdspan<int, std::extents<int, 4, 4>, std::layout_right,
                        std::aligned_accessor<int, 16>> m(p);
            return m[1, 2];
        }
        constexpr bool fmt() {
            char buf[16]{};
            return std::to_chars(buf, buf + 16, 42).ec == std::errc{};
        }
        static_assert(fmt());
        constexpr auto kLine = std::hardware_destructive_interference_size;
        unsigned loc(std::source_location s = std::source_location::current()) { return s.line(); }
        """,
    ),
    Probe(
        "std_atomic_ref_mutable_and_address",
        True,
        """
        #include <atomic>
        void const *f(int &x) {
            std::atomic_ref<int> r(x);
            r.store(1, std::memory_order_release);
            return r.address();
        }
        """,
    ),
    # --- Clang 23 safety & ABI attributes (expected OK) ---
    Probe(
        "clang_safety_and_abi_attributes",
        True,
        """
        struct [[clang::trivial_abi]] Handle {
            int fd;
            ~Handle();
            [[clang::reinitializes]] void reset();
        };
        struct [[gsl::Owner]] Own { int *data() const; };
        struct [[gsl::Pointer]] Ptr { int *p; Ptr(Own const &); };
        struct Holder {
            int const *p;
            void bind(int const &x [[clang::lifetime_capture_by_this]]) { p = &x; }
            int const *view() const [[clang::lifetimebound]] { return p; }
        };
        void visit(int *p [[clang::noescape]]);
        int callee(int x);
        int tail(int x) { [[clang::musttail]] return callee(x); }
        struct NonTriv { ~NonTriv(); };
        [[clang::no_destroy]] NonTriv global_obj;
        """,
        extra_flags=("-Werror=unknown-attributes", "-Werror=ignored-attributes"),
    ),
    Probe(
        "clang_lifetime_safety_flag",
        True,
        """
        int ok(int &x) { int *p = &x; return *p; }
        """,
        extra_flags=("-Wlifetime-safety",),
    ),
    Probe(
        "clang_pt_guarded_by",
        False,
        """
        struct __attribute__((capability("mutex"))) Mutex {};
        struct S {
            Mutex m;
            int *p __attribute__((pt_guarded_by(m)));
            int bad() { return *p; }
        };
        """,
        extra_flags=("-Werror=thread-safety-analysis",),
    ),
    # --- Half there / compiler quirks (expected FAIL as documented) ---
    Probe(
        "half_template_for_std_array",
        False,
        """
        #include <array>
        constexpr int f() {
            std::array<int, 3> a{1, 2, 3};
            int s = 0;
            template for (auto x : a) s += x;
            return s;
        }
        """,
    ),
    Probe(
        "half_template_for_iota",
        False,
        """
        #include <ranges>
        constexpr int f() {
            int s = 0;
            template for (constexpr auto x : std::views::iota(0, 3)) s += x;
            return s;
        }
        """,
    ),
    Probe(
        "half_template_for_index_seq_constexpr_var",
        False,
        """
        #include <utility>
        template <int N> constexpr int f() {
            int s = 0;
            template for (constexpr auto I : std::make_index_sequence<N>{}) s += I;
            return s;
        }
        static_assert(f<3>() == 3);
        """,
    ),
    Probe(
        "half_constexpr_placement_new_byte_buffer",
        False,
        """
        #include <new>
        constexpr int f() {
            alignas(int) unsigned char buf[sizeof(int)];
            int *p = ::new (static_cast<void *>(buf)) int(42);
            return *p;
        }
        static_assert(f() == 42);
        """,
    ),
    Probe(
        "half_atomic_ref_const_t",
        False,
        """
        #include <atomic>
        int f(int const &x) { return std::atomic_ref<int const>(x).load(std::memory_order_relaxed); }
        """,
    ),
    Probe(
        "half_concept_template_parameter",
        True,
        """
        template <typename T> concept Any = true;
        template <template <typename> concept C> struct Box {};
        Box<Any> b;
        """,
    ),
    # --- Missing in Clang 23 / libc++ 23 (expected FAIL) ---
    Probe("missing_reflection", False, "#include <meta>\nconstexpr auto r = ^^int;"),
    Probe("missing_contracts", False, "int f(int x) pre(x > 0) { return x; }"),
    Probe("missing_function_ref", False, "#include <functional>\nvoid f(std::function_ref<void()>);"),
    Probe(
        "missing_move_only_function",
        False,
        "#include <functional>\nvoid f(std::move_only_function<void()>);",
    ),
    Probe(
        "missing_views_chunk",
        False,
        "#include <array>\n#include <ranges>\nauto f(std::array<int, 4> &a) { return a | std::views::chunk(2); }",
    ),
    Probe("missing_inplace_vector", False, "#include <inplace_vector>\nstd::inplace_vector<int, 4> v;"),
    Probe(
        "missing_start_lifetime_as",
        False,
        "#include <memory>\nstruct S { int x; };\nS *f(void *p) { return std::start_lifetime_as<S>(p); }",
    ),
    Probe(
        "missing_atomic_fetch_max",
        False,
        "#include <atomic>\nint f(std::atomic<int> &a) { return a.fetch_max(5); }",
    ),
    Probe(
        "missing_trivial_unions",
        False,
        "struct S { int x = 1; };\nunion U { int a; S b; };\nU u;",
    ),
    Probe(
        "missing_is_layout_compatible",
        False,
        "#include <type_traits>\nstruct A { int x; }; struct B { int y; };\nstatic_assert(std::is_layout_compatible_v<A, B>);",
    ),
    Probe("missing_hazard_pointer", False, "#include <hazard_pointer>\nint x;"),
    Probe("missing_rcu", False, "#include <rcu>\nint x;"),
)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--verbose", "-v", action="store_true", help="print every probe result")
    args = parser.parse_args()

    if not CLANG.is_file():
        print(f"error: prebuilt clang++ not found at {CLANG}", file=sys.stderr)
        return 2

    mismatches = 0
    for probe in PROBES:
        proc = subprocess.run(
            [str(CLANG), *BASE_FLAGS, *probe.extra_flags],
            input=probe.code,
            text=True,
            capture_output=True,
        )
        ok = proc.returncode == 0
        matched = ok == probe.expected
        if not matched:
            mismatches += 1
        if args.verbose or not matched:
            tag = "MATCH" if matched else "DRIFT"
            state = "OK" if ok else "FAIL"
            want = "OK" if probe.expected else "FAIL"
            first_err = next(
                (l for l in proc.stderr.splitlines() if "error:" in l),
                "",
            )
            suffix = f" ({first_err})" if first_err and not matched else ""
            print(f"[{tag}] {probe.name:52s} got={state:4s} expected={want:4s}{suffix}")

    total = len(PROBES)
    if mismatches == 0:
        print(f"probe_cpp26: {total}/{total} probes match references/cpp26.md")
        return 0
    print(f"probe_cpp26: {mismatches}/{total} probe(s) drifted from references/cpp26.md", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
