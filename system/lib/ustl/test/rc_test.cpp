/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
/// Host smoke test for the redesigned intrusive Rc/Weak (ustl::rc.hpp).
///
/// Covers: strong/weak counts, weak upgrade/lock races, polymorphic
/// destruction, disposer priority, single-threaded policy, into_raw/from_raw
/// ownership transfer, and the rc_recycle / rc_destroy hooks.

#include <ustl/rc.hpp>

#include <utility>

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

int DESTROYED = 0;

struct Item: ustl::RefCounted<Item> {
    int value;
    explicit Item(int v) : value(v) {}
    ~Item() {
        ++DESTROYED;
    }
};
static_assert(!std::is_polymorphic_v<Item>, "non-polymorphic RefCounted must not carry a vtable");
static_assert(sizeof(ustl::RefCounted<Item>) == 8,
              "RefCounted must pack strong and weak u32 counts into 8 bytes");

// Polymorphic hierarchy: base Rc must destroy the most-derived object.
struct Animal: ustl::RefCounted<Animal> {
    virtual ~Animal() = default;
};
struct Dog: Animal {
    ~Dog() override {
        ++DESTROYED;
    }
};

// Disposer customization: nested Disposer takes priority over operator delete.
struct Cached: ustl::RefCounted<Cached> {
    static int FREED;
    struct Disposer {
        auto operator()(Cached *) const noexcept -> void {
            ++Cached::FREED;
        }
    };
    ~Cached() {
        ++DESTROYED;
    }
};
int Cached::FREED = 0;

// Single-threaded (non-atomic) policy: the default `Rc<T>` (Rust's `Rc`).
struct St: ustl::RefCounted<St> {
    ~St() {
        ++DESTROYED;
    }
};

// Thread-safe (atomic) policy: used with `Arc<T>` (Rust's `Arc`).
struct Shared: ustl::RefCounted<Shared, ustl::sync::ThreadSafePolicy> {
    ~Shared() {
        ++DESTROYED;
    }
};
static_assert(sizeof(ustl::RefCounted<Shared, ustl::sync::ThreadSafePolicy>) == 8,
              "atomic RefCounted must pack strong and weak u32 counts into 8 bytes");

// Recycle hook: a link in a chain whose destructor would release the next
// link. Without the hook, dropping the head recurses once per link; with it,
// the outermost release runs the chain as a loop -- the kernel's SafeDeleter
// for dispatchers, in miniature.
// An object whose last release is parked instead of finished, so that the state
// between "the last owner let go" and "the destructor is over" can be looked at.
// The state is what a destructor blocked on a lock is in.
struct Parked: ustl::RefCounted<Parked> {
    static Parked *PARKED;

    static auto rc_recycle(Parked *object) noexcept -> void {
        PARKED = object;
    }

    auto finish() -> void {
        rc_finish();
    }

    ~Parked() {
        ++DESTROYED;
    }
};
Parked *Parked::PARKED = nullptr;

struct Link: ustl::RefCounted<Link> {
    static Link *PENDING;
    static bool DELETING;
    static int RECYCLED;

    ustl::Rc<Link> next;
    Link *next_to_delete = nullptr;

    ~Link() {
        ++DESTROYED;
    }

    static auto rc_recycle(Link *link) noexcept -> void {
        ++RECYCLED;
        if (DELETING) {
            link->next_to_delete = PENDING;
            PENDING = link;
            return;
        }
        DELETING = true;
        while (link != nullptr) {
            link->rc_finish();
            link = PENDING;
            if (link != nullptr) {
                PENDING = link->next_to_delete;
            }
        }
        DELETING = false;
    }
};
Link *Link::PENDING = nullptr;
bool Link::DELETING = false;
int Link::RECYCLED = 0;

// Custom destroy hook: takes over payload destruction when strong reaches 0.
struct CustomDestroyed: ustl::RefCounted<CustomDestroyed> {
    static int HOOK_CALLS;
    static int DTOR_CALLS;

    int kind = 0;

    static auto rc_destroy(CustomDestroyed *object) noexcept -> void {
        ++HOOK_CALLS;
        object->~CustomDestroyed();
    }

    ~CustomDestroyed() {
        ++DTOR_CALLS;
    }
};
int CustomDestroyed::HOOK_CALLS = 0;
int CustomDestroyed::DTOR_CALLS = 0;

void *RECLAIMED_PTR = nullptr;

// Multiple inheritance where RefCounted is not at offset 0: reclaim() must
// still hand the complete object's address to the deallocator.
struct PolyPrefix {
    virtual ~PolyPrefix() = default;
    std::uint64_t pad = 0x12345678ULL;
};
struct MultiPoly: PolyPrefix, ustl::RefCounted<MultiPoly> {
    struct Disposer {
        auto operator()(MultiPoly *ptr) const noexcept -> void {
            RECLAIMED_PTR = ptr;
            ::operator delete(ptr);
        }
    };
    ~MultiPoly() override {
        ++DESTROYED;
    }
};

struct NonPolyPrefix {
    std::uint64_t pad = 0x87654321ULL;
};
struct MultiNonPoly: NonPolyPrefix, ustl::RefCounted<MultiNonPoly> {
    struct Disposer {
        auto operator()(MultiNonPoly *ptr) const noexcept -> void {
            RECLAIMED_PTR = ptr;
            ::operator delete(ptr);
        }
    };
    ~MultiNonPoly() {
        ++DESTROYED;
    }
};
static_assert(!std::is_polymorphic_v<MultiNonPoly>,
              "non-polymorphic multiple-inheritance RefCounted must not carry a vtable");

auto test_basic() {
    DESTROYED = 0;
    auto a = ustl::Rc<Item>::adopt(new Item(1));
    assert(a->value == 1);
    assert(a.use_count() == 1);
    assert(a.is_unique());
    {
        auto b = a; // copy
        assert(a.use_count() == 2);
        assert(!a.is_unique());
        assert(a.try_get_mut() == nullptr);
        auto c = std::move(b); // move
        assert(a.use_count() == 2);
        assert(c.use_count() == 2);
        assert(c->value == 1);
    }
    assert(a.use_count() == 1);
    a = nullptr;
    assert(!a);
    assert(DESTROYED == 1);
}

auto test_weak() {
    DESTROYED = 0;
    auto a = ustl::Rc<Item>::adopt(new Item(7));
    auto w = a.downgrade();
    assert(!w.expired());
    {
        auto b = w.lock();
        assert(b);
        assert(b.use_count() == 2);
        assert(b->value == 7);
    }
    assert(a.use_count() == 1);
    a = nullptr;
    assert(DESTROYED == 1); // payload gone
    assert(w.expired());
    assert(!w.lock()); // cannot resurrect a destroyed object
    auto w2 = w;       // copy of expired weak
    assert(w2.expired());
    w = nullptr;
    assert(w.expired());
}

auto test_polymorphic() {
    DESTROYED = 0;
    ustl::Rc<Animal> a = ustl::Rc<Dog>::adopt(new Dog());
    assert(a.use_count() == 1);
    a = nullptr;
    assert(DESTROYED == 1); // ~Dog ran through Animal*

    DESTROYED = 0;
    auto dog = ustl::Rc<Dog>::adopt(new Dog());
    auto up = ustl::upcast<Animal>(std::move(dog));
    assert(up && up.use_count() == 1);
    up = nullptr;
    assert(DESTROYED == 1);
}

auto test_disposer() {
    DESTROYED = 0;
    Cached::FREED = 0;
    {
        auto c = ustl::Rc<Cached>::adopt(new Cached());
        assert(c.use_count() == 1);
    }
    assert(DESTROYED == 1);     // payload destroyed first
    assert(Cached::FREED == 1); // then storage reclaimed by Disposer
}

auto test_arc() {
    DESTROYED = 0;
    ustl::Arc<Shared> s = ustl::Arc<Shared>::adopt(new Shared());
    auto copy = s; // Arc copies share ownership
    assert(s.use_count() == 2);
    auto w = s.downgrade(); // Weak<Shared, ThreadSafePolicy>
    assert(w.lock());
    s = nullptr;
    copy = nullptr;
    assert(DESTROYED == 1);
    assert(!w.lock());
}

auto test_single_threaded() {
    DESTROYED = 0;
    {
        ustl::Rc<St, ustl::sync::SingleThreadedPolicy> s =
            ustl::Rc<St, ustl::sync::SingleThreadedPolicy>::adopt(new St());
        auto w = s.downgrade();
        assert(!w.expired());
        assert(w.lock());
    }
    assert(DESTROYED == 1);
}

auto test_into_raw() {
    DESTROYED = 0;
    auto a = ustl::Rc<Item>::adopt(new Item(3));
    auto *raw = a.into_raw();
    assert(!a);
    assert(raw->value == 3);
    assert(DESTROYED == 0);              // transferred ref keeps the object alive
    auto b = ustl::Rc<Item>::adopt(raw); // incrementing re-wrap
    assert(b.use_count() == 2);
    b = nullptr;
    assert(DESTROYED == 0); // still held by the raw (leaked) ref
    // The remaining strong reference is intentionally leaked: into_raw()
    // transfers ownership out of the counting machinery.
}

auto test_collective_weak_ref() -> void {
    DESTROYED = 0;
    auto a = ustl::Arc<Shared>::adopt(new Shared());
    assert(a->strong_count() == 1);
    assert(a->weak_count() == 1);
    {
        auto b = a;
        auto c = b;
        assert(a->strong_count() == 3);
        // Strong copies share one implicit weak reference and must not touch m_weak.
        assert(a->weak_count() == 1);
        auto w = a.downgrade();
        assert(a->weak_count() == 2);
        auto locked = w.lock();
        assert(locked);
        assert(a->strong_count() == 4);
        assert(a->weak_count() == 2);
    }
    assert(a->strong_count() == 1);
    assert(a->weak_count() == 1);
    a = nullptr;
    assert(DESTROYED == 1);
}

auto test_recycle() {
    DESTROYED = 0;
    Link::RECYCLED = 0;

    // A strong reference that is not the last one does not recycle.
    {
        auto a = ustl::Rc<Link>::adopt(new Link());
        {
            auto b = a;
        }
        assert(Link::RECYCLED == 0);
        assert(DESTROYED == 0);
    }
    assert(Link::RECYCLED == 1);
    assert(DESTROYED == 1);

    // A chain long enough that recursing once per link would exhaust the
    // stack: every link must still be destroyed, by the loop.
    constexpr int LENGTH = 1'000'000;
    DESTROYED = 0;
    Link::RECYCLED = 0;
    {
        auto head = ustl::Rc<Link>::adopt(new Link());
        auto *tail = head.as_ptr_mut();
        for (int i = 1; i < LENGTH; ++i) {
            tail->next = ustl::Rc<Link>::adopt(new Link());
            tail = tail->next.as_ptr_mut();
        }
    }
    assert(Link::RECYCLED == LENGTH);
    assert(DESTROYED == LENGTH);
    assert(Link::PENDING == nullptr && !Link::DELETING);
}

auto test_dying() {
    DESTROYED = 0;
    Parked::PARKED = nullptr;

    // Nobody has owned a fresh object, and it is not being destroyed.
    auto *fresh = new Parked();
    assert(fresh->strong_count() == 0 && !fresh->is_dying());

    // A live object can be adopted again from its bare pointer.
    auto owner = ustl::Rc<Parked>::adopt(fresh);
    assert(fresh->strong_count() == 1 && !fresh->is_dying());
    {
        auto again = ustl::Rc<Parked>::try_adopt(fresh);
        assert(again && again.as_ptr() == fresh);
        assert(fresh->strong_count() == 2);
    }
    assert(fresh->strong_count() == 1);

    // Once the last owner lets go the object is dying, and refuses everything
    // that would give it a new one, until its destructor is over.
    owner = nullptr;
    assert(Parked::PARKED == fresh);
    assert(fresh->strong_count() == 0 && fresh->is_dying());
    assert(!fresh->lock_strong());
    assert(!ustl::Rc<Parked>::try_adopt(fresh));
    assert(fresh->strong_count() == 0 && DESTROYED == 0);

    // The state the refusals leave behind is the state they found.
    fresh->finish();
    assert(DESTROYED == 1);
}

auto test_from_raw() -> void {
    DESTROYED = 0;
    auto empty = ustl::Rc<Item>::from_raw(nullptr);
    assert(!empty);

    auto a = ustl::Rc<Item>::adopt(new Item(9));
    auto *raw = a.into_raw();
    assert(!a);
    assert(DESTROYED == 0);

    auto b = ustl::Rc<Item>::from_raw(raw);
    assert(b);
    assert(b.use_count() == 1);
    assert(b->value == 9);
    assert(DESTROYED == 0);

    b = nullptr;
    assert(DESTROYED == 1);
}

auto test_rc_destroy() -> void {
    CustomDestroyed::HOOK_CALLS = 0;
    CustomDestroyed::DTOR_CALLS = 0;
    {
        auto obj = ustl::Rc<CustomDestroyed>::adopt(new CustomDestroyed());
        assert(obj.use_count() == 1);
    }
    assert(CustomDestroyed::HOOK_CALLS == 1);
    assert(CustomDestroyed::DTOR_CALLS == 1);
}

auto test_multiple_inheritance_reclaim() -> void {
    // Polymorphic first base keeps RefCounted at a non-zero offset regardless
    // of whether RefCounted itself has a vtable.
    DESTROYED = 0;
    RECLAIMED_PTR = nullptr;
    auto *poly = new MultiPoly();
    auto *const poly_rc = static_cast<ustl::RefCounted<MultiPoly> *>(poly);
    assert(static_cast<void *>(poly) != static_cast<void *>(poly_rc));
    {
        auto owned = ustl::Rc<MultiPoly>::adopt(poly);
        assert(owned->pad == 0x12345678ULL);
    }
    assert(DESTROYED == 1);
    assert(RECLAIMED_PTR == static_cast<void *>(poly));

    // Non-polymorphic first base: mirrors JobDispatcher::DebugExceptionate.
    DESTROYED = 0;
    RECLAIMED_PTR = nullptr;
    auto *non_poly = new MultiNonPoly();
    auto *const non_poly_rc = static_cast<ustl::RefCounted<MultiNonPoly> *>(non_poly);
    assert(static_cast<void *>(non_poly) != static_cast<void *>(non_poly_rc));
    {
        auto owned = ustl::Rc<MultiNonPoly>::adopt(non_poly);
        assert(owned->pad == 0x87654321ULL);
    }
    assert(DESTROYED == 1);
    assert(RECLAIMED_PTR == static_cast<void *>(non_poly));
}

} // namespace

auto main() -> int {
    test_basic();
    test_arc();
    test_weak();
    test_polymorphic();
    test_disposer();
    test_single_threaded();
    test_into_raw();
    test_collective_weak_ref();
    test_recycle();
    test_dying();
    test_from_raw();
    test_rc_destroy();
    test_multiple_inheritance_reclaim();
    std::printf("all rc tests passed\n");
    return 0;
}
