/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Standalone smoke driver for ours_fuzzer() targets outside the libFuzzer
// variant. Replays checked-in seed corpus files (when OURS_FUZZ_CORPUS_DIR is
// defined), deterministic boundary/PRNG inputs, and any file paths passed on
// the command line into LLVMFuzzerTestOneInput.
#include <ours/types.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <cstdio>
#include <cstdlib>

// NOLINTNEXTLINE(readability-identifier-naming) -- libFuzzer ABI entry point
extern "C" auto LLVMFuzzerTestOneInput(u8 const *data, usize size) -> int;

namespace {
constexpr auto SMOKE_SEED = u64{0x6f7572735f66757aULL};
constexpr auto SMOKE_ITERS = usize{256};
constexpr auto MAX_SMOKE_SIZE = usize{512};

auto splitmix64(u64 &state) -> u64 {
    state += u64{0x9e3779b97f4a7c15ULL};
    auto z = state;
    z = (z ^ (z >> 30)) * u64{0xbf58476d1ce4e5b9ULL};
    z = (z ^ (z >> 27)) * u64{0x94d049bb133111ebULL};
    return z ^ (z >> 31);
}

auto run_one(std::vector<u8> const &bytes) -> void {
    auto const *ptr = bytes.data();
    if (bytes.empty()) {
        static constexpr auto DUMMY = u8{0};
        ptr = &DUMMY;
    }
    auto _ = LLVMFuzzerTestOneInput(ptr, bytes.size()); // libFuzzer contract: return value reserved
}

auto run_file(std::filesystem::path const &path) -> bool {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        std::fprintf(stderr, "fuzz-smoke: cannot open %s\n", path.c_str());
        return false;
    }
    auto const end_pos = input.tellg();
    if (end_pos < 0) {
        std::fprintf(stderr, "fuzz-smoke: cannot size %s\n", path.c_str());
        return false;
    }
    auto const size = static_cast<usize>(end_pos);
    std::vector<u8> bytes(size);
    input.seekg(0);
    if (size > 0 && !input.read(reinterpret_cast<char *>(bytes.data()), end_pos)) {
        std::fprintf(stderr, "fuzz-smoke: cannot read %s\n", path.c_str());
        return false;
    }
    run_one(bytes);
    return true;
}

auto run_directory(std::filesystem::path const &dir) -> bool {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return true;
    }
    std::vector<std::filesystem::path> files;
    for (auto const &entry: std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            files.push_back(entry.path());
        }
    }
    if (ec) {
        std::fprintf(stderr, "fuzz-smoke: error scanning %s: %s\n", dir.c_str(),
                     ec.message().c_str());
        return false;
    }
    std::sort(files.begin(), files.end());
    for (auto const &file: files) {
        if (!run_file(file)) {
            return false;
        }
    }
    return true;
}

auto run_smoke_inputs() -> void {
    // Fixed edge inputs: empty, single-byte extremes, and small repeating patterns.
    run_one({});
    run_one({0x00});
    run_one({0xFF});
    run_one({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    run_one(std::vector<u8>(64, 0xFF));

    auto state = SMOKE_SEED;
    std::vector<u8> bytes;
    bytes.reserve(MAX_SMOKE_SIZE);
    for (auto i = usize{0}; i < SMOKE_ITERS; ++i) {
        auto const len = static_cast<usize>(splitmix64(state) % (MAX_SMOKE_SIZE + 1));
        bytes.resize(len);
        for (auto j = usize{0}; j < len; ++j) {
            bytes[j] = static_cast<u8>(splitmix64(state) & 0xFFU);
        }
        run_one(bytes);
    }
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    if (argc > 1) {
        for (auto i = 1; i < argc; ++i) {
            auto const path = std::filesystem::path(argv[i]);
            std::error_code ec;
            auto ok = false;
            if (std::filesystem::is_directory(path, ec)) {
                ok = run_directory(path);
            } else {
                ok = run_file(path);
            }
            if (!ok) {
                return 1;
            }
        }
        return 0;
    }

#ifdef OURS_FUZZ_CORPUS_DIR
    constexpr auto CORPUS_DIR = std::string_view{OURS_FUZZ_CORPUS_DIR};
    if (!CORPUS_DIR.empty()) {
        if (!run_directory(std::filesystem::path(CORPUS_DIR))) {
            return 1;
        }
    }
#endif
    run_smoke_inputs();
    return 0;
}
