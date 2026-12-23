
struct annotate {
    char const *nm;
};

struct entry {
    char const *nm;
    void (*fn)();
};

template <std::meta::info R>
inline constinit entry registry_entry = ;

consteval {
    template for (auto constexpr r: std::meta::members_of(^^::)) {
        template registry_entry<r>;
    }
}

[[= annotate()]] auto f() - > void;