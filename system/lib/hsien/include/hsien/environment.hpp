#ifndef HSIEN_ENVIRONMENT_HPP
#define HSIEN_ENVIRONMENT_HPP

#include <span>

#include <cstddef>

namespace hsien {

/// A global stage around a whole run: SetUp once before the run's first test,
/// TearDown once after its last. A fixture is the per-test shape of the same
/// idea; an environment is the per-run one. The stage names match a
/// fixture's, so a test file spells both the same way.
///
/// What frames the two calls -- where an assertion inside them records, and
/// what a failed one does to the run -- belongs to the framework that walks
/// the registry, not to this class.
class Environment {
  public:
    Environment() = default;

    // Out of line (environment.cpp): a trivial default body never lands a
    // coverage counter in the header, and the stages an environment does not
    // override would show this line forever unreached.
    virtual ~Environment();

    /// The defaults are no-ops: an environment overrides only the stage it
    /// actually has.
    virtual auto SetUp() -> void;
    virtual auto TearDown() -> void;
};

/// The environments a run sets up, in registration order. A fixed table: a
/// registration appends into its own slot, so it needs no heap and no
/// constructor order, and a boot-time initializer can register into the
/// image's registry before any run starts. A registration that finds the
/// table full is counted rather than lost, so the run can report it instead
/// of passing without a stage its tests were written against.
class EnvironmentRegistry final {
  public:
    static constexpr std::size_t CAPACITY = 8;

    constexpr EnvironmentRegistry() noexcept = default;

    // The table holds the environments' addresses: a copy would register
    // every one of them twice.
    EnvironmentRegistry(EnvironmentRegistry const &) = delete;
    auto operator=(EnvironmentRegistry const &) -> EnvironmentRegistry & = delete;
    EnvironmentRegistry(EnvironmentRegistry &&) = delete;
    auto operator=(EnvironmentRegistry &&) -> EnvironmentRegistry & = delete;
    ~EnvironmentRegistry() = default;

    /// The image's one registry, the one a test file registers into at
    /// namespace scope. Constant-initialized, so it is ready before the first
    /// boot-time initializer that registers into it.
    [[nodiscard]]
    static auto image() noexcept -> EnvironmentRegistry &;

    /// Appends |environment|. False when the table is full, which is counted
    /// in dropped().
    [[nodiscard]]
    auto add(Environment &environment) noexcept -> bool;

    [[nodiscard]]
    auto entries() const noexcept -> std::span<Environment *const> {
        return std::span<Environment *const>{m_entries, m_count};
    }

    /// How many registrations found the table full.
    [[nodiscard]]
    auto dropped() const noexcept -> std::size_t {
        return m_dropped;
    }

  private:
    Environment *m_entries[CAPACITY]{};
    std::size_t m_count{};
    std::size_t m_dropped{};
};

} // namespace hsien

#endif // HSIEN_ENVIRONMENT_HPP
