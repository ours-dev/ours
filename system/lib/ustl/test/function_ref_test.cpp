/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
/// Host test for ustl::function::FunctionRef (ustl/function/function_ref.hpp).

#include <ustl/function/function_ref.hpp>

#include <array>
#include <type_traits>

#include <cassert>
#include <cstddef>

namespace {
using ustl::function::FunctionRef;

static_assert(sizeof(FunctionRef<void()>) == 2 * sizeof(void *));
static_assert(std::is_trivially_copyable_v<FunctionRef<void()>>);
static_assert(std::is_trivially_copyable_v<FunctionRef<int(int, int)>>);

auto free_add(int a, int b) -> int {
    return a + b;
}

auto run_callback(FunctionRef<int(int)> const fn, int const x) -> int {
    return fn ? fn(x) : -1;
}

auto run_void(FunctionRef<void(int &)> const fn, int &x) -> void {
    if (fn) {
        fn(x);
    }
}

auto test_empty_and_nullptr() -> void {
    FunctionRef<int(int)> empty;
    assert(!empty);
    assert(run_callback(empty, 5) == -1);
    assert(run_callback(nullptr, 5) == -1);
    assert(run_callback({}, 5) == -1);

    int (*null_fp)(int, int) = nullptr;
    FunctionRef<int(int, int)> from_null_fp{null_fp};
    assert(!from_null_fp);
}

auto test_function_pointer() -> void {
    FunctionRef<int(int, int)> ref{&free_add};
    assert(ref);
    assert(ref(19, 23) == 42);

    FunctionRef<int(int, int)> ref_decay{free_add};
    assert(ref_decay);
    assert(ref_decay(10, 5) == 15);
}

auto test_large_capture_and_mutable() -> void {
    // Larger than ustl::function::Function's 24-byte inline SBO limit.
    std::array<std::size_t, 16> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = i + 1;
    }

    int calls = 0;
    auto const result = run_callback(
        [payload, &calls](int const x) mutable -> int {
            calls += 1;
            int sum = x;
            for (auto const v: payload) {
                sum += static_cast<int>(v);
            }
            return sum;
        },
        4);
    assert(calls == 1);
    assert(result == 4 + (16 * 17) / 2);
}

auto test_void_return_and_mutation() -> void {
    int value = 10;
    run_void(
        [](int &v) -> int {
            v += 7;
            return v;
        },
        value);
    assert(value == 17);
}

} // namespace

auto main() -> int {
    test_empty_and_nullptr();
    test_function_pointer();
    test_large_capture_and_mutable();
    test_void_return_and_mutation();
    return 0;
}
