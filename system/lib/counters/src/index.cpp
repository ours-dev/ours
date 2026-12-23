/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <ranges>
#include <utility>

#include <counters/index.hpp>

namespace counters {
namespace {
    using ours::Status;

    /// A segment is a name of its own: something, with no slash in it.
    auto is_segment(std::string_view const text) -> bool {
        return !text.empty() && !text.contains('/');
    }

    /// The text of a descriptor's name, up to its NUL; none when it has no NUL in its bytes.
    auto name_of(ours::CounterDescriptor const &descriptor) -> ustl::Option<std::string_view> {
        auto const end = std::ranges::find(descriptor.name, '\0');
        if (end == std::ranges::end(descriptor.name)) {
            return ustl::none();
        }
        return ustl::some(std::string_view{std::ranges::begin(descriptor.name), end});
    }
} // namespace

auto Index::Counter::id() const -> NodeId {
    return NodeId{m_node};
}

auto Index::Counter::segment() const -> std::string_view {
    return m_index->m_nodes[m_node].segment;
}

auto Index::Counter::index() const -> u32 {
    return m_index->m_nodes[m_node].counter;
}

auto Index::Counter::type() const -> ours::CounterType {
    return m_index->m_nodes[m_node].type;
}

auto Index::Counter::unit() const -> ours::CounterUnit {
    return m_index->m_nodes[m_node].unit;
}

auto Index::Counter::flags() const -> ours::CounterFlags {
    return m_index->m_nodes[m_node].flags;
}

auto Index::CounterAt::operator()(u32 const node) const -> Counter {
    return Counter{index, node};
}

auto Index::Group::id() const -> NodeId {
    return NodeId{m_node};
}

auto Index::Group::segment() const -> std::string_view {
    return m_index->m_nodes[m_node].segment;
}

auto Index::Group::entry() const -> Entry {
    return Entry{m_index, m_node};
}

auto Index::Group::children() const -> Children {
    return Children{m_index, m_index->m_nodes[m_node].first_child};
}

auto Index::Group::child(std::string_view const segment) const -> ustl::Option<Entry> {
    auto const place = m_index->locate(m_node, segment);
    if (place.found == NO_NODE) {
        return ustl::none();
    }
    return ustl::some(Entry{m_index, place.found});
}

auto Index::Group::counters() const -> Counters {
    auto const &node = m_index->m_nodes[m_node];
    auto const all = std::span<u32 const>{m_index->m_counters};
    return Counters{all.subspan(node.first_counter, node.last_counter - node.first_counter),
                    CounterAt{m_index}};
}

auto Index::Group::relative_name(Counter const counter, std::span<char> const out) const
    -> ustl::Option<std::string_view> {
    // The name is the segments from just below this group down to the counter, so find how long it
    // is by walking up, and write it from the end.
    auto const &nodes = m_index->m_nodes;
    auto length = usize{0};
    auto reached = false;
    for (auto current = std::to_underlying(counter.id()); current != NO_NODE;
         current = nodes[current].parent) {
        if (current == m_node) {
            reached = true;
            break;
        }
        if (length != 0) {
            length += 1;
        }
        length += nodes[current].segment.size();
    }
    if (!reached || length > out.size()) {
        return ustl::none();
    }
    auto at = length;
    for (auto current = std::to_underlying(counter.id()); current != m_node;
         current = nodes[current].parent) {
        auto const &segment = nodes[current].segment;
        at -= segment.size();
        std::ranges::copy(segment, out.begin() + static_cast<std::ptrdiff_t>(at));
        if (at != 0) {
            at -= 1;
            out[at] = '.';
        }
    }
    return ustl::some(std::string_view{out.data(), length});
}

auto Index::Entry::id() const -> NodeId {
    return NodeId{m_node};
}

auto Index::Entry::segment() const -> std::string_view {
    return m_index->m_nodes[m_node].segment;
}

auto Index::Entry::as_group() const -> ustl::Option<Group> {
    if (m_index->is_counter(m_node)) {
        return ustl::none();
    }
    return ustl::some(Group{m_index, m_node});
}

auto Index::Entry::as_counter() const -> ustl::Option<Counter> {
    if (!m_index->is_counter(m_node)) {
        return ustl::none();
    }
    return ustl::some(Counter{m_index, m_node});
}

auto Index::Children::Iterator::operator*() const -> Entry {
    return Entry{m_index, m_current};
}

auto Index::Children::Iterator::operator++() -> Iterator & {
    m_current = m_index->m_nodes[m_current].next_sibling;
    return *this;
}

auto Index::make_node(std::string_view const segment, u32 const parent, u32 const previous)
    -> ustl::Option<u32> {
    if (m_node_count >= MAX_NODES) {
        return ustl::none();
    }
    auto const id = m_node_count++;
    auto &made = m_nodes[id];
    made = Node{};
    made.segment = segment;
    made.parent = parent;
    if (previous == NO_NODE) {
        made.next_sibling = m_nodes[parent].first_child;
        m_nodes[parent].first_child = id;
    } else {
        made.next_sibling = m_nodes[previous].next_sibling;
        m_nodes[previous].next_sibling = id;
    }
    return ustl::some(id);
}

auto Index::locate(u32 const directory, std::string_view const segment) const -> Place {
    // The siblings are in order, so what is not below |segment| is where it is or would be.
    auto place = Place{.previous = NO_NODE, .found = NO_NODE};
    for (auto current = m_nodes[directory].first_child; current != NO_NODE;
         current = m_nodes[current].next_sibling) {
        if (m_nodes[current].segment >= segment) {
            if (m_nodes[current].segment == segment) {
                place.found = current;
            }
            break;
        }
        place.previous = current;
    }
    return place;
}

auto Index::enter(u32 const directory, std::string_view const segment) -> ustl::Option<u32> {
    auto const place = locate(directory, segment);
    if (place.found != NO_NODE) {
        return ustl::some(place.found);
    }
    return make_node(segment, directory, place.previous);
}

auto Index::insert(std::string_view const name, u32 const counter, ours::CounterType const type,
                   ours::CounterUnit const unit, ours::CounterFlags const flags) -> Status {
    // The last segment is the counter and the segments before it are the groups it is in.
    auto directory = u32{0};
    auto last = name;
    if (auto const dot = name.rfind('.'); dot != std::string_view::npos) {
        auto const groups = name.substr(0, dot);
        if (groups.empty()) {
            return Status::InvArgs;
        }
        last = name.substr(dot + 1);
        for (auto const part: groups | std::views::split('.')) {
            auto const segment = std::string_view{part};
            if (!is_segment(segment)) {
                return Status::InvArgs;
            }
            // A counter has nothing below it.
            if (is_counter(directory)) {
                return Status::AlreadyExists;
            }
            auto const entered = enter(directory, segment);
            if (entered.is_none()) {
                return Status::NoResource;
            }
            directory = *entered;
        }
    }
    if (!is_segment(last)) {
        return Status::InvArgs;
    }
    if (is_counter(directory)) {
        return Status::AlreadyExists;
    }
    auto const place = locate(directory, last);
    if (place.found != NO_NODE) {
        return Status::AlreadyExists;
    }
    auto const made = make_node(last, directory, place.previous);
    if (made.is_none()) {
        return Status::NoResource;
    }
    m_nodes[*made].counter = counter;
    m_nodes[*made].type = type;
    m_nodes[*made].unit = unit;
    m_nodes[*made].flags = flags;
    return Status::Ok;
}

auto Index::clear() -> void {
    m_nodes[0] = Node{};
    m_node_count = 1;
    m_counter_count = 0;
}

auto Index::build(std::span<ours::CounterDescriptor const> const descriptors)
    -> ustl::Result<void, BuildError> {
    // A refused build leaves the root alone in the tree.
    clear();
    if (descriptors.size() > MAX_COUNTERS) {
        return ustl::err(
            BuildError{.status = Status::NoResource, .descriptor = descriptors.size()});
    }

    for (auto const index: std::views::iota(usize{0}, descriptors.size())) {
        auto const name = name_of(descriptors[index]);
        auto status = Status::InvArgs;
        if (name.is_some()) {
            status = insert(*name, static_cast<u32>(index), descriptors[index].type,
                            descriptors[index].unit, descriptors[index].flags);
        }
        if (status != Status::Ok) {
            clear();
            return ustl::err(BuildError{.status = status, .descriptor = index});
        }
    }
    number_counters();
    return ustl::ok();
}

auto Index::number_counters() -> void {
    // A walk in depth-first order that keeps no stack: every node knows its parent, so going back
    // up is a step along it.
    auto rank = u32{0};
    auto current = u32{0};
    auto descending = true;
    while (true) {
        auto &visited = m_nodes[current];
        if (descending) {
            visited.first_counter = rank;
            if (visited.counter != NO_COUNTER) {
                m_counters[rank] = current;
                rank += 1;
                visited.last_counter = rank;
            } else if (visited.first_child != NO_NODE) {
                current = visited.first_child;
                continue;
            } else {
                visited.last_counter = rank;
            }
            descending = false;
        }
        if (current == 0) {
            break;
        }
        if (visited.next_sibling != NO_NODE) {
            current = visited.next_sibling;
            descending = true;
            continue;
        }
        // The last child of its parent: every counter the parent covers has been numbered.
        current = visited.parent;
        m_nodes[current].last_counter = rank;
    }
    m_counter_count = rank;
}

auto Index::root() const -> Group {
    return Group{this, 0};
}

auto Index::entry(NodeId const id) const -> Entry {
    return Entry{this, std::to_underlying(id)};
}

auto Index::find(std::string_view const dotted) const -> ustl::Option<Entry> {
    auto found = root().entry();
    for (auto const part: dotted | std::views::split('.')) {
        auto const segment = std::string_view{part};
        auto const group = found.as_group();
        if (segment.empty() || group.is_none()) {
            return ustl::none();
        }
        auto const next = group->child(segment);
        if (next.is_none()) {
            return ustl::none();
        }
        found = *next;
    }
    return ustl::some(found);
}
} // namespace counters
