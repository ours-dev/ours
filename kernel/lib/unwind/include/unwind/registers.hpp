/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef UNWIND_REGISTERS_HPP
#define UNWIND_REGISTERS_HPP 1

#include <unwind/arch.hpp>

#include <cstddef>
#include <cstdint>

namespace unwind {

/// The register subset a CFA-based walk needs. `pc` is the instruction
/// pointer of the frame being unwound *from*, `sp`/`bp` the corresponding
/// stack pointer and frame pointer as they were at `pc`.
///
/// Architecture-specific DWARF register numbers live in `<unwind/arch.hpp>`
/// (`DwarfArch`).
struct Registers final {
    std::uint64_t pc;
    std::uint64_t sp;
    std::uint64_t bp;

    /// Whether `pc` is a return address, read off the stack by a step,
    /// rather than the exact pc of an interrupted instruction. A return
    /// address points just past its call; when the call is the last
    /// instruction of a function, that is past the function, into the next
    /// one or into no function at all. The call, and the rules that hold at
    /// it, are at `pc - 1`, which is still inside the caller. Unwinder::step()
    /// sets it; whoever builds the first frame leaves it false.
    bool pc_is_return_address = false;
};

} // namespace unwind

#endif // #ifndef UNWIND_REGISTERS_HPP
