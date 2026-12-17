#ifndef OURS_TASK_AUTO_MIGRATE_DISABLER_HPP
#define OURS_TASK_AUTO_MIGRATE_DISABLER_HPP

namespace ours::task {
class AutoMigrateDisabler {
    using Self = AutoMigrateDisabler;

  public:
    AutoMigrateDisabler() {}
    ~AutoMigrateDisabler() {}

  private:
    /// Whether this scope still holds migration off, as AutoPreemptDisabler keeps for preemption.
    /// Nothing sets it yet.
    bool m_disabled;
};

} // namespace ours::task

#endif // OURS_TASK_AUTO_MIGRATE_DISABLER_HPP
