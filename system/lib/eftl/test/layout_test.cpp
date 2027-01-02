/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <eftl/elf/details/dyn.hpp>
#include <eftl/elf/details/segment.hpp>
#include <eftl/elf/details/structures.hpp>
#include <eftl/elf/details/types.hpp>
#include <eftl/elf/relocations.hpp>

#include <type_traits>

#include <cstddef>

static_assert(sizeof(eftl::elf::Elf64Half) == sizeof(u16));
static_assert(sizeof(eftl::elf::Elf64Word) == sizeof(u32));
static_assert(sizeof(eftl::elf::Elf64Ehdr) == 64);
static_assert(sizeof(eftl::elf::Elf64Phdr) == 56);
static_assert(offsetof(eftl::elf::Elf64Ehdr, e_entry) == 24);
static_assert(offsetof(eftl::elf::Elf64Phdr, p_offset) == 8);
static_assert(sizeof(eftl::elf::Elf64Dyn) == 16);

static_assert(sizeof(eftl::elf::Elf32Phdr) == 32);
static_assert(sizeof(eftl::elf::Elf32Dyn) == 8);
static_assert(offsetof(eftl::elf::Elf64Dyn, d_val) == 8);

// Records are copied out of a file's bytes, whatever they derive from.
template <typename... Records>
inline constexpr bool ARE_RECORDS =
    ((std::is_standard_layout_v<Records> && std::is_trivially_copyable_v<Records>) && ...);
static_assert(ARE_RECORDS<eftl::elf::Elf32Phdr, eftl::elf::Elf64Phdr, eftl::elf::Elf32Dyn,
                          eftl::elf::Elf64Dyn>);

// What the observers fill in starts with its first member: its base takes no room.
static_assert(sizeof(eftl::elf::StrTableInfo<eftl::elf::Traits64>) ==
              sizeof(eftl::elf::StrTableInfo<eftl::elf::Traits64>::StrTable));

namespace {
template <typename Traits>
struct SegmentSeen {
    typename Traits::Segment &segment;
};

template <typename Segment>
auto test_segment_reads_its_record() -> int {
    Segment segment{};
    segment.p_type = static_cast<u32>(eftl::elf::SegType::Load);
    segment.p_flags = static_cast<u32>(eftl::elf::SegPerms::Writable);
    segment.p_offset = 0x10;
    segment.p_vaddr = 0x4000;
    segment.p_filesz = 0x20;
    segment.p_memsz = 0x30;
    segment.p_align = 8;
    auto const &record = segment;
    if (record.type() != eftl::elf::SegType::Load ||
        record.permissions() != eftl::elf::SegPerms::Writable || record.file_offset() != 0x10 ||
        record.va_begin() != 0x4000 || record.va_limit() != 0x4030 || record.va_size() != 0x30 ||
        record.file_size() != 0x20 || record.alignment() != 8) {
        return 1;
    }
    auto const observer = segment.template make_observer<SegmentSeen>();
    if (&observer.segment != &segment) {
        return 2;
    }
    return 0;
}

template <typename Dynamic>
auto test_dynamic_reads_its_record() -> int {
    Dynamic dynamic{};
    dynamic.d_tag = static_cast<decltype(dynamic.d_tag)>(eftl::elf::DynTag::Needed);
    dynamic.d_val = 0x32;
    if (dynamic.tag() != eftl::elf::DynTag::Needed || dynamic.value() != 0x32) {
        return 1;
    }
    return 0;
}
} // namespace

auto main() -> int {
    if (auto const result = test_segment_reads_its_record<eftl::elf::Elf32Phdr>(); result != 0) {
        return result;
    }
    if (auto const result = test_segment_reads_its_record<eftl::elf::Elf64Phdr>(); result != 0) {
        return 10 + result;
    }
    if (auto const result = test_dynamic_reads_its_record<eftl::elf::Elf32Dyn>(); result != 0) {
        return 20 + result;
    }
    if (auto const result = test_dynamic_reads_its_record<eftl::elf::Elf64Dyn>(); result != 0) {
        return 30 + result;
    }
    return 0;
}
