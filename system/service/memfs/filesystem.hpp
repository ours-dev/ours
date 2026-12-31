/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef MEMFS_FILESYSTEM_HPP
#define MEMFS_FILESYSTEM_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include <prot/io.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// A tree of directories and files in this process's memory, and what a connection holds of it.
/// It knows nothing of ours.io's messages or rights: those are the server's (server.hpp).
///
/// A path given here has passed ioservice::is_valid_path(): "." or names joined by '/', none of
/// them empty, "." or "..".
namespace memfs {
/// What a file's bytes are counted in, and the unit the kernel gives a VMO memory in.
inline constexpr auto PAGE_SIZE = u64{4096};

enum class NodeKind : u8 {
    Directory,
    File,
};

/// A node's place in the pool.
enum class NodeId : u32 {
    Root = 0,
};

/// One entry of a directory, as a listing gives it. |name| is valid until the directory changes.
struct Entry {
    std::string_view name;
    NodeKind kind;
    /// The cursor the listing goes on from.
    u64 next;
};

class Filesystem;

/// A node held open: it, and a file's bytes, last at least as long as this does, whether or not
/// its name is still there. Move-only; the destructor lets go.
///
/// The members that take a path want a directory, those that take an offset a file. The caller
/// asks kind() first.
class OpenNode final {
  public:
    OpenNode(OpenNode &&other) noexcept;
    auto operator=(OpenNode &&other) noexcept -> OpenNode &;
    OpenNode(OpenNode const &) = delete;
    auto operator=(OpenNode const &) -> OpenNode & = delete;
    ~OpenNode();

    /// The same node, held once more.
    [[nodiscard]]
    auto clone() const -> OpenNode;

    [[nodiscard]]
    auto kind() const -> NodeKind;

    /// Opens what |path| names from this directory. NotFound when a name is not there, NotDir when
    /// the path goes through a file.
    [[nodiscard]]
    auto open(std::string_view path) const -> ustl::Result<OpenNode, ours::Status>;

    /// Makes an empty node of |kind| at |path| and opens it.
    ///
    /// Errors, nothing being made: as open() for the directory it goes in, which must also still
    /// have its own name (NotFound); AlreadyExists; NoResource when the pool is full.
    [[nodiscard]]
    auto create(std::string_view path, NodeKind kind) const -> ustl::Result<OpenNode, ours::Status>;

    /// Takes the name |path| away. The node goes with it, or once nobody has it open.
    /// Errors: as open(); NotEmpty for a directory with entries.
    [[nodiscard]]
    auto unlink(std::string_view path) const -> ours::Status;

    /// The first entry at or after |cursor|, 0 to begin with: "." first, then the names in no
    /// useful order. An entry that stays while a listing runs is given once, whatever else is made
    /// or removed meanwhile.
    [[nodiscard]]
    auto entry_from(u64 cursor) const -> ustl::Option<Entry>;

    /// Copies the bytes at |offset| into |out| and returns how many: fewer than asked at the end of
    /// the file, 0 past it.
    [[nodiscard]]
    auto read(u64 offset, std::span<u8> out) const -> ustl::Result<usize, ours::Status>;

    /// Writes |bytes| at |offset| and returns how many fitted: fewer than given only when the
    /// filesystem is full. What lies between the old size and |offset| reads as zero.
    ///
    /// Errors, the size unchanged: NoSpace when not one byte fits; the kernel's status when it has
    /// no memory, and what lies past the size is then unspecified.
    [[nodiscard]]
    auto write(u64 offset, std::span<u8 const> bytes) const -> ustl::Result<usize, ours::Status>;

    /// Empties the file and gives its memory back.
    auto truncate() const -> void;

  private:
    friend class Filesystem;

    OpenNode(Filesystem &filesystem, NodeId id);

    auto let_go() -> void;

    /// Null once moved from.
    Filesystem *m_filesystem;
    NodeId m_id;
};

/// The nodes and what they hold. Everything is done through an OpenNode, root()'s to begin with,
/// and the Filesystem outlives them all.
///
/// Invariants: a node is in use while it has a name or a holder, and its bytes last as long as it
/// is; a directory without a name has no entries; used() never passes the capacity.
class Filesystem final {
  public:
    /// The directories and files there may be at once, the root among them.
    static constexpr auto MAX_NODES = usize{128};

    /// All files together hold at most |capacity| bytes, a whole number of pages.
    explicit Filesystem(u64 capacity);

    Filesystem(Filesystem const &) = delete;
    auto operator=(Filesystem const &) -> Filesystem & = delete;

    [[nodiscard]]
    auto root() -> OpenNode;

    /// The bytes the files hold, each file counted in whole pages.
    [[nodiscard]]
    auto used() const -> u64 {
        return m_used;
    }

  private:
    friend class OpenNode;

    struct Node {
        /// The directory its name is in: none for the root, and once the name is gone.
        ustl::Option<NodeId> parent;
        NodeKind kind = NodeKind::Directory;
        u8 name_size = 0;
        std::array<char, prot::io::MAX_NAME_LENGTH> name{};
        /// How many OpenNodes hold it.
        u32 holders = 0;
        /// A file's bytes. The VMO is made by the first write, as large as the whole filesystem may
        /// hold, since it takes memory only where it is written; Invalid while the file is empty.
        ours::Uandle vmo = ours::Uandle::Invalid;
        u64 size = 0;

        [[nodiscard]]
        auto in_use() const -> bool {
            return parent.is_some() || holders != 0;
        }

        [[nodiscard]]
        auto is_in(NodeId const directory) const -> bool {
            return parent.is_some() && *parent == directory;
        }

        [[nodiscard]]
        auto name_view() const -> std::string_view {
            return {name.data(), name_size};
        }
    };

    static_assert(prot::io::MAX_NAME_LENGTH <= 0xFF, "name_size is a u8");

    /// A name and the directory it is, or would be, in.
    struct Place {
        NodeId directory;
        std::string_view name;
    };

    [[nodiscard]]
    auto node(NodeId const id) -> Node & {
        return m_nodes[std::to_underlying(id)];
    }

    [[nodiscard]]
    auto find(Place place) const -> ustl::Result<NodeId, ours::Status>;

    [[nodiscard]]
    auto walk(NodeId from, std::string_view path) const -> ustl::Result<NodeId, ours::Status>;

    /// Walks to the directory the last name of |path| is in. NotDir when that is a file.
    [[nodiscard]]
    auto locate(NodeId from, std::string_view path) const -> ustl::Result<Place, ours::Status>;

    auto empty(Node &file) -> void;

    /// Frees |node| if neither a name nor a holder is left.
    auto recycle(Node &node) -> void;

    std::array<Node, MAX_NODES> m_nodes{};
    u64 m_capacity;
    u64 m_used = 0;
};
} // namespace memfs

#endif // #ifndef MEMFS_FILESYSTEM_HPP
