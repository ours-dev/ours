/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <vector>

#include "../filesystem.hpp"
#include <fake_kernel.hpp>
#include <gtest/gtest.h>

namespace {
using memfs::Filesystem;
using memfs::NodeKind;
using memfs::OpenNode;
using memfs::PAGE_SIZE;
using ours::Status;

/// What a filesystem of the tests may hold: few enough pages to fill.
constexpr auto CAPACITY = 4 * PAGE_SIZE;

auto bytes_of(std::string_view const text) -> std::span<u8 const> {
    return {reinterpret_cast<u8 const *>(text.data()), text.size()};
}

template <typename T>
auto status_of(ustl::Result<T, Status> const &result) -> Status {
    if (result.is_err()) {
        return result.unwrap_err();
    }
    return Status::Ok;
}

class FilesystemTest: public ::testing::Test {
  protected:
    FilesystemTest() {
        fake::kernel().reset();
    }

    auto file(std::string_view const path) -> OpenNode {
        return m_root.create(path, NodeKind::File).unwrap();
    }

    auto directory(std::string_view const path) -> OpenNode {
        return m_root.create(path, NodeKind::Directory).unwrap();
    }

    static auto text_of(OpenNode const &node) -> std::string {
        auto out = std::array<u8, 64>{};
        auto const read = node.read(0, out).unwrap();
        return {reinterpret_cast<char const *>(out.data()), read};
    }

    /// Every entry's name, "." included, in the order a listing gives them.
    static auto names_in(OpenNode const &node) -> std::vector<std::string> {
        auto names = std::vector<std::string>{};
        for (auto entry = node.entry_from(0); entry.is_some();
             entry = node.entry_from(entry->next)) {
            names.emplace_back(entry->name);
        }
        return names;
    }

    Filesystem m_filesystem{CAPACITY};
    OpenNode m_root = m_filesystem.root();
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(FilesystemTest, APathWalksThroughDirectories) {
    directory("a");
    directory("a/b");
    auto _ = file("a/b/c").write(0, bytes_of("deep"));

    EXPECT_EQ(text_of(m_root.open("a/b/c").unwrap()), "deep");
    EXPECT_EQ(text_of(m_root.open("a").unwrap().open("b/c").unwrap()), "deep");
    EXPECT_EQ(m_root.open("a/b").unwrap().kind(), NodeKind::Directory);
    EXPECT_EQ(m_root.open(".").unwrap().kind(), NodeKind::Directory);
}

TEST_F(FilesystemTest, AWalkSaysWhetherANameIsMissingOrIsAFile) {
    file("f");
    EXPECT_EQ(status_of(m_root.open("gone")), Status::NotFound);
    EXPECT_EQ(status_of(m_root.open("gone/x")), Status::NotFound);
    EXPECT_EQ(status_of(m_root.open("f/x")), Status::NotDir);
}

TEST_F(FilesystemTest, CreatingNeedsADirectoryAndAFreeName) {
    file("f");
    EXPECT_EQ(status_of(m_root.create("f", NodeKind::File)), Status::AlreadyExists);
    EXPECT_EQ(status_of(m_root.create("f", NodeKind::Directory)), Status::AlreadyExists);
    EXPECT_EQ(status_of(m_root.create(".", NodeKind::Directory)), Status::AlreadyExists);
    EXPECT_EQ(status_of(m_root.create("gone/x", NodeKind::File)), Status::NotFound);
    EXPECT_EQ(status_of(m_root.create("f/x", NodeKind::File)), Status::NotDir);
}

TEST_F(FilesystemTest, TheSameNameInTwoDirectoriesIsTwoFiles) {
    directory("a");
    directory("b");
    auto _ = file("a/x").write(0, bytes_of("in a"));
    auto _ = file("b/x").write(0, bytes_of("in b"));
    EXPECT_EQ(text_of(m_root.open("a/x").unwrap()), "in a");
    EXPECT_EQ(text_of(m_root.open("b/x").unwrap()), "in b");
}

TEST_F(FilesystemTest, ANameMayBeAsLongAsTheProtocolCarries) {
    auto const longest = std::string(prot::io::MAX_NAME_LENGTH, 'n');
    file(longest);
    EXPECT_EQ(status_of(m_root.open(longest)), Status::Ok);
    EXPECT_EQ(status_of(m_root.open(longest.substr(1))), Status::NotFound);
}

TEST_F(FilesystemTest, ADirectoryWithEntriesIsNotRemoved) {
    directory("d");
    file("d/f");
    EXPECT_EQ(m_root.unlink("d"), Status::NotEmpty);
    EXPECT_EQ(m_root.unlink("d/f"), Status::Ok);
    EXPECT_EQ(m_root.unlink("d"), Status::Ok);
    EXPECT_EQ(m_root.unlink("d"), Status::NotFound);
    EXPECT_EQ(status_of(m_root.open("d")), Status::NotFound);
}

TEST_F(FilesystemTest, ARemovedFileKeepsItsBytesUntilTheLastHolderLetsGo) {
    auto _ = file("f").write(0, bytes_of("kept"));
    {
        auto const first = m_root.open("f").unwrap();
        auto const second = first.clone();
        EXPECT_EQ(m_root.unlink("f"), Status::Ok);
        EXPECT_EQ(status_of(m_root.open("f")), Status::NotFound);
        EXPECT_EQ(text_of(first), "kept");
        EXPECT_EQ(text_of(second), "kept");
        EXPECT_EQ(m_filesystem.used(), PAGE_SIZE);
        EXPECT_EQ(fake::kernel().open_vmos(), 1U);
    }
    EXPECT_EQ(m_filesystem.used(), 0U);
    EXPECT_EQ(fake::kernel().open_vmos(), 0U);
}

TEST_F(FilesystemTest, ANewFileIsNotTheRemovedOneItsNameBelongedTo) {
    auto const old = file("f");
    auto _ = old.write(0, bytes_of("old"));
    ASSERT_EQ(m_root.unlink("f"), Status::Ok);
    auto const fresh = file("f");
    EXPECT_EQ(text_of(fresh), "");
    auto _ = fresh.write(0, bytes_of("new"));
    EXPECT_EQ(text_of(old), "old");
}

TEST_F(FilesystemTest, NothingIsMadeInARemovedDirectory) {
    auto const held = directory("d");
    ASSERT_EQ(m_root.unlink("d"), Status::Ok);
    EXPECT_EQ(status_of(held.create("x", NodeKind::File)), Status::NotFound);
    EXPECT_EQ(names_in(held), std::vector<std::string>{"."});
}

TEST_F(FilesystemTest, AFullPoolRefusesOneMoreNodeAndARemovedOneMakesRoom) {
    // The root is a node too.
    for (auto i = usize{1}; i < Filesystem::MAX_NODES; ++i) {
        file(std::format("f{}", i));
    }
    EXPECT_EQ(status_of(m_root.create("one-more", NodeKind::File)), Status::NoResource);
    EXPECT_EQ(m_root.unlink("f7"), Status::Ok);
    EXPECT_EQ(status_of(m_root.create("one-more", NodeKind::File)), Status::Ok);
}

TEST_F(FilesystemTest, BytesAreReadBackAcrossPagesAndEndAtTheSize) {
    auto const node = file("f");
    auto written = std::vector<u8>(PAGE_SIZE + 100);
    for (auto i = usize{0}; i < written.size(); ++i) {
        written[i] = static_cast<u8>(i * 7);
    }
    EXPECT_EQ(node.write(0, written).unwrap(), written.size());
    auto back = std::vector<u8>(2 * PAGE_SIZE);
    EXPECT_EQ(node.read(0, back).unwrap(), written.size());
    EXPECT_TRUE(std::ranges::equal(std::span{back}.first(written.size()), written));
    EXPECT_EQ(node.read(written.size(), back).unwrap(), 0U);
    EXPECT_EQ(node.read(written.size() + 1, back).unwrap(), 0U);
}

TEST_F(FilesystemTest, AWritePastTheEndLeavesZerosBetween) {
    auto const node = file("f");
    auto _ = node.write(0, bytes_of("ab"));
    auto _ = node.write(4, bytes_of("ef"));
    EXPECT_EQ(text_of(node), std::string_view("ab\0\0ef", 6));
}

TEST_F(FilesystemTest, TruncatingGivesTheBytesBackAndShowsNoneOfThemAgain) {
    auto const node = file("f");
    auto _ = node.write(0, bytes_of("secret"));
    node.truncate();
    EXPECT_EQ(text_of(node), "");
    EXPECT_EQ(m_filesystem.used(), 0U);
    EXPECT_EQ(fake::kernel().open_vmos(), 0U);
    auto _ = node.write(6, bytes_of("x"));
    EXPECT_EQ(text_of(node), std::string_view("\0\0\0\0\0\0x", 7));
}

TEST_F(FilesystemTest, AllFilesTogetherHoldNoMoreThanTheCapacity) {
    auto const first = file("first");
    auto const second = file("second");
    auto const three_pages = std::vector<u8>(3 * PAGE_SIZE);
    EXPECT_EQ(first.write(0, three_pages).unwrap(), three_pages.size());
    // One page is left: the write is cut to it, and the next finds none.
    EXPECT_EQ(second.write(0, three_pages).unwrap(), PAGE_SIZE);
    EXPECT_EQ(status_of(second.write(PAGE_SIZE, bytes_of("x"))), Status::NoSpace);
    EXPECT_EQ(m_filesystem.used(), CAPACITY);
    // What is written over takes no more room.
    EXPECT_EQ(second.write(0, bytes_of("x")).unwrap(), 1U);
    EXPECT_EQ(second.write(PAGE_SIZE, {}).unwrap(), 0U);

    first.truncate();
    EXPECT_EQ(second.write(PAGE_SIZE, bytes_of("x")).unwrap(), 1U);
}

TEST_F(FilesystemTest, TheRestOfAPageAFileHasIsItsOwnToFill) {
    auto const node = file("f");
    auto const almost = std::vector<u8>(CAPACITY - 1);
    EXPECT_EQ(node.write(0, almost).unwrap(), almost.size());
    EXPECT_EQ(node.write(CAPACITY - 1, bytes_of("xy")).unwrap(), 1U);
}

TEST_F(FilesystemTest, AWriteTheKernelHasNoMemoryForLeavesTheSize) {
    auto const node = file("f");
    fake::kernel().fail_next_vmo_call(Status::NoMemory);
    EXPECT_EQ(status_of(node.write(0, bytes_of("x"))), Status::NoMemory);
    EXPECT_EQ(text_of(node), "");
    EXPECT_EQ(m_filesystem.used(), 0U);

    auto _ = node.write(0, bytes_of("ab"));
    fake::kernel().fail_next_vmo_call(Status::NoMemory);
    EXPECT_EQ(status_of(node.write(2, bytes_of("cd"))), Status::NoMemory);
    EXPECT_EQ(text_of(node), "ab");
    EXPECT_EQ(m_filesystem.used(), PAGE_SIZE);
}

TEST_F(FilesystemTest, AListingNamesEachEntryOnceWhileEntriesAreRemoved) {
    file("a");
    directory("b");
    file("b/not-here");
    file("c");
    EXPECT_EQ(names_in(m_root), (std::vector<std::string>{".", "a", "b", "c"}));

    // What `rm -r` does: remove each entry as it is listed.
    auto removed = std::vector<std::string>{};
    ASSERT_EQ(m_root.unlink("b/not-here"), Status::Ok);
    for (auto entry = m_root.entry_from(1); entry.is_some();
         entry = m_root.entry_from(entry->next)) {
        removed.emplace_back(entry->name);
        EXPECT_EQ(m_root.unlink(removed.back()), Status::Ok);
    }
    EXPECT_EQ(removed, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(names_in(m_root), std::vector<std::string>{"."});
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
