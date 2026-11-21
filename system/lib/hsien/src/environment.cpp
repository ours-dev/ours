#include <hsien/environment.hpp>

namespace hsien {

Environment::~Environment() = default;

auto Environment::SetUp() -> void {}

auto Environment::TearDown() -> void {}

namespace {

    /// constinit: registrations come from other files' dynamic initializers,
    /// so the table must not wait for one of its own.
    constinit EnvironmentRegistry IMAGE_REGISTRY;

} // namespace

auto EnvironmentRegistry::image() noexcept -> EnvironmentRegistry & {
    return IMAGE_REGISTRY;
}

auto EnvironmentRegistry::add(Environment &environment) noexcept -> bool {
    if (m_count == CAPACITY) {
        ++m_dropped;
        return false;
    }
    m_entries[m_count] = &environment;
    ++m_count;
    return true;
}

} // namespace hsien
