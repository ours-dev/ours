/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
/// Compiles-and-runs the code examples from docs/rc.md to keep the tutorial honest.

#include <ustl/rc.hpp>

#include <utility>

#include <cassert>
#include <cstdint>

namespace {

int DESTROYED = 0;

// ==== 快速开始（§2）====
class Session: public ustl::RefCounted<Session> {
  public:
    explicit Session(int id) : m_id(id) {}
    [[nodiscard]]
    auto id() const -> int {
        return m_id;
    }
    ~Session() {
        ++DESTROYED;
    }

  private:
    int m_id;
};

auto quickstart() -> void {
    DESTROYED = 0;
    auto session = ustl::Rc<Session>::adopt(new Session(42));
    auto copy = session;
    auto weak = session.downgrade();
    assert(session->id() == 42);
    assert(copy.use_count() == 2);
    copy = nullptr;
    assert(weak.lock());
    session = nullptr;
    assert(DESTROYED == 1);
    assert(!weak.lock());
}

// ==== 线程策略（§4）====
class CpuLocalObj: public ustl::RefCounted<CpuLocalObj, ustl::sync::SingleThreadedPolicy> {
  public:
    ~CpuLocalObj() {
        ++DESTROYED;
    }
};

auto policies() -> void {
    DESTROYED = 0;
    ustl::Rc<CpuLocalObj, ustl::sync::SingleThreadedPolicy> o =
        ustl::Rc<CpuLocalObj, ustl::sync::SingleThreadedPolicy>::adopt(new CpuLocalObj());
    assert(o);
    o = nullptr;
    assert(DESTROYED == 1);
}

// ==== 模式 B：单例保活（§6）====
static Session *SINGLETON;

auto singleton() -> void {
    DESTROYED = 0;
    auto rc = ustl::Rc<Session>::adopt(new Session(1));
    SINGLETON = rc.into_raw();                     // 让渡，计数 1 永久保活
    auto handle = ustl::adopt<Session>(SINGLETON); // 递增回包
    assert(handle.use_count() == 2);
    handle = nullptr; // 回 1
    // 单例永不回收（有意的）；测试收尾时手动回收
    auto fin = ustl::Rc<Session>::adopt(SINGLETON);
    fin = nullptr;
    SINGLETON = nullptr;
}

// ==== 模式 C：缓存 / 观察者（§6）====
auto weak_cache() -> void {
    DESTROYED = 0;
    class CacheEntry: public ustl::RefCounted<CacheEntry> {
      public:
        ~CacheEntry() {
            ++DESTROYED;
        }
    };
    ustl::Rc<CacheEntry> entry = ustl::Rc<CacheEntry>::adopt(new CacheEntry());
    ustl::Weak<CacheEntry> slot = entry.downgrade();
    if (auto hit = slot.lock()) {
        (void)hit;
    }
    entry = nullptr;
    assert(DESTROYED == 1);
    assert(!slot.lock()); // 命中失败，不悬垂
}

// ==== 模式 D1：嵌套 Disposer（§6）====
struct SelfCache;
struct MemCache: ustl::RefCounted<MemCache> {
    static int FREED;
    struct Disposer {
        auto operator()(MemCache *) const noexcept -> void {
            ++MemCache::FREED;
        }
    };
    ~MemCache() {
        ++DESTROYED;
    }
};
int MemCache::FREED = 0;

auto disposer_class() -> void {
    DESTROYED = 0;
    MemCache::FREED = 0;
    {
        auto m = ustl::Rc<MemCache>::adopt(new MemCache());
    }
    assert(DESTROYED == 1);
    assert(MemCache::FREED == 1); // 自定义回收优先于 delete
}

// ==== 模式 E：向上转型（§6）====
class BaseObj: public ustl::RefCounted<BaseObj> {
  public:
    virtual ~BaseObj() = default;
};
class DerivedObj final: public BaseObj {
  public:
    ~DerivedObj() override {
        ++DESTROYED;
    }
};

auto upcast_example() -> void {
    DESTROYED = 0;
    ustl::Rc<DerivedObj> derived = ustl::Rc<DerivedObj>::adopt(new DerivedObj());
    ustl::Rc<BaseObj> base = ustl::upcast<BaseObj>(std::move(derived));
    assert(base);
    base = nullptr;
    assert(DESTROYED == 1);
}

} // namespace

auto main() -> int {
    quickstart();
    policies();
    singleton();
    weak_cache();
    disposer_class();
    upcast_example();
    return 0;
}
