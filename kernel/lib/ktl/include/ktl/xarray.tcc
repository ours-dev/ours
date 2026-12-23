#include <ktl/xarray.hpp>

#define TEMPLATE \
    template <typename Allocator, typename Config>
#define XARRAY_CURSOR \
    Xarray<Allocator, Config>::Cursor

namespace ktl {
    TEMPLATE 
    auto XARRAY_CURSOR::expand(Entry head) -> ustl::Option<usize> {
        usize shift = 0;
        usize max_idx = index_;

        if (head.is_null()) {
            // No root yet: shift is how many slot bits cover index_ without a node.
            while ((max_idx >> shift) >= kMaxSlots) {
                shift += kSlotsBits;
            }
            return ustl::some(shift);
        }

        NodePtrMut node = nullptr;
        if (head.is_node()) {
            node = head.node();
            shift = node->shift + kSlotsBits;
        }

        while (max_idx > head.max_index()) {
            node = owner_->alloc_node(shift);
            if (!node) {
                return ustl::none(); // Status::OutOfMem
            }
            if (head.is_value()) {
                node->nr_values += 1;
            }

            node->set_entry(0, head);

            head = Entry::make_node(node);

            owner_->payload_.entry = head;
            shift += kSlotsBits;
        }

        node_ = node;
        return ustl::some(shift);
    }

    TEMPLATE 
    auto XARRAY_CURSOR::create_slots() -> ustl::Option<Entry> {
        Entry entry, *slot;
        usize shift, order = shift_;
        NodePtrMut node = node_;
        if (at_root()) {
            entry = owner_->payload_.entry;
            shift = expand(entry);
            if (!shift) {
                return ustl::none();
            }
            // expand() may install a new root; read the entry owner holds again.
            entry = owner_->payload_.entry;
            slot = &owner_->payload_.entry;
        } else if (node)  {
            shift = node->shift;
            entry = node->get_entry(index_);
            slot = &node_->slots[offset_];
        } else {
            shift = 0;
            entry = owner_->payload_.entry;
            slot = &owner_->payload_.entry;
        }

        while (shift > order) {
            shift -= kSlotsBits;
            if (entry.is_null()) {
                node = owner_->alloc_node(shift);
                if (!node) {
                    break;
                }
                *slot = Entry::make_node(node);
            } else if (entry.is_node()) {
                node = entry.node();
            } else {
                break;
            }

            entry = descend(node);
            slot = &node->slots[offset_];
        }

        return entry;
    }

    TEMPLATE 
    auto XARRAY_CURSOR::store(Entry value) -> ktl::Result<Entry> {
        if (!value.is_null()) {
            create_slots();
        }
    }

    TEMPLATE FORCE_INLINE 
    auto XARRAY_CURSOR::descend(NodePtrMut node) -> Entry {
        offset_ = node->get_offset(index_);
        return node->get_entry(index_);
    }

    TEMPLATE 
    auto XARRAY_CURSOR::load() -> Entry {
        Entry entry = owner_->payload_.entry;
        while (entry.is_node()) {
            NodePtrMut node = entry.node();
            if (shift_ > node->shift) {
                break;
            }

            entry = node->get_entry(index_);
            if (!node->shift) {
                break;
            }
        }

        return entry;
    }

} // namespace ktl

#undef TEMPLATE
#undef XARRAY_CURSOR