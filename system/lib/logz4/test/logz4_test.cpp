/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <logz4/clock.hpp>
#include <logz4/domain.hpp>
#include <logz4/filter.hpp>
#include <logz4/log.hpp>
#include <logz4/ring.hpp>

#include <string>
#include <string_view>
#include <utility>

#include <cassert>

namespace {
std::string EMERGENCY;

class CaptureLogger final: public logz4::Logger {
  public:
    auto write(char const *s, usize n) -> void override {
        text.append(s, n);
        ++writes;
    }

    auto write_panic(char const *s, usize n) -> void override {
        panic_text.append(s, n);
        ++panic_writes;
    }

    std::string text;
    usize writes = 0;
    std::string panic_text;
    usize panic_writes = 0;
};

constexpr auto &ALPHA = logz4::Domain::NAMED<"alpha">;
constexpr auto &BETA = logz4::Domain::NAMED<"beta">;

auto read_time() -> logz4::Time {
    return 42;
}

auto read_cpu() -> u32 {
    return 3;
}

auto reset() -> void {
    logz4::ring::reset_for_test();
    logz4::set_clock(nullptr);
    logz4::set_cpu(nullptr);
    logz4::set_min_level(logz4::Level::Trace);
    ALPHA.clear_min_level();
    BETA.clear_min_level();
    logz4::Domain::NAMED<"kshell">.clear_min_level();
    logz4::current_domain_slot() = nullptr;
    EMERGENCY.clear();
}

// Two stand-ins for per-thread slots, for the test that swaps the hook.
logz4::Domain const *SLOT_A = nullptr;
logz4::Domain const *SLOT_B = nullptr;

auto slot_a() -> logz4::Domain const *& {
    return SLOT_A;
}

auto slot_b() -> logz4::Domain const *& {
    return SLOT_B;
}

/// One line logged from inside `Name`'s scope.
template <logz4::DomainName Name, typename... Args>
auto log_in(logz4::Level level, std::string_view fmt, Args &&...args) -> void {
    logz4::LogDomain<Name> domain;
    logz4::log(level, fmt, std::forward<Args>(args)...);
}
} // namespace

auto logz4::emergency_write(char const *s, usize n) -> void {
    EMERGENCY.append(s, n);
}

auto main() -> int {
    CaptureLogger logger;
    logz4::init(&logger);

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("hello {}", 7);
        assert(logger.writes == 1);
        assert(logger.text == "[info] hello 7\n");
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_clock(read_time);
        logz4::set_cpu(read_cpu);
        log::warn("x");
        assert(logger.text == "[42 cpu3 warn] x\n");
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_min_level(logz4::Level::Error);
        log::info("dropped");
        log::error("kept");
        assert(logger.text == "[error] kept\n");
        assert(logger.writes == 1);
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("{}", std::string(600, 'a'));
        assert(logger.writes == 1);
        assert(logger.text.find("...") != std::string::npos);
        assert(logger.text.back() == '\n');
        assert(logger.text.size() <= logz4::ring::LINE_BYTES);
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("one");
        log::warn("two");
        CaptureLogger dump;
        assert(logz4::ring::dump_to(dump) == 2);
        assert(dump.text == "[info] one\n[warn] two\n");
    }

    // A tail replays the newest records only, oldest of them first, and a
    // tail longer than what the ring holds is the whole ring.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("one");
        log::info("two");
        log::info("three");
        CaptureLogger tail;
        assert(logz4::ring::dump_tail_to(tail, 2) == 2);
        assert(tail.text == "[info] two\n[info] three\n");
        CaptureLogger all;
        assert(logz4::ring::dump_tail_to(all, logz4::ring::SLOT_COUNT + 1) == 3);
        assert(all.text == "[info] one\n[info] two\n[info] three\n");
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("ringed");
        logger.text.clear();
        logz4::dump_recent();
        assert(logger.text == "[info] ringed\n");
    }

    {
        reset();
        class NullLike final: public logz4::Logger {
          public:
            auto write(char const *, usize) -> void override {}

            [[nodiscard]]
            auto is_null() const -> bool override {
                return true;
            }
        };
        NullLike null_like;
        logz4::set_global_logger(null_like);
        log::info("silent");
        log::error("boom");
        assert(EMERGENCY == "[error] boom\n");
        EMERGENCY.clear();
        logz4::dump_recent();
        assert(EMERGENCY.find("[error] boom\n") != std::string::npos);
    }

    // A line in a domain prints the name after the bracket, and nothing else
    // about the line changes.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log_in<"alpha">(logz4::Level::Info, "hello {}", 7);
        assert(logger.writes == 1);
        assert(logger.text == "[info] (alpha) hello 7\n");
    }

    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_clock(read_time);
        logz4::set_cpu(read_cpu);
        log_in<"alpha">(logz4::Level::Warn, "x");
        assert(logger.text == "[42 cpu3 warn] (alpha) x\n");
    }

    // One name, one object: a second mention of "alpha" is the same Domain,
    // so a floor set through either spelling governs both.
    {
        assert(&logz4::Domain::NAMED<"alpha"> == &ALPHA);
        assert(&logz4::Domain::NAMED<"beta"> != &ALPHA);
        assert(std::string_view(BETA.name()) == "beta");
    }

    // A domain follows the global floor until it is given its own.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        assert(!ALPHA.own_min_level().has_value());
        logz4::set_min_level(logz4::Level::Warn);
        assert(ALPHA.min_level() == logz4::Level::Warn);
        log_in<"alpha">(logz4::Level::Info, "dropped");
        log_in<"alpha">(logz4::Level::Warn, "kept");
        assert(logger.text == "[warn] (alpha) kept\n");
    }

    // Its own floor may be looser than the global one: that is the use --
    // one subsystem's debug output with everyone else held at error.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_min_level(logz4::Level::Error);
        ALPHA.set_min_level(logz4::Level::Debug);
        log_in<"alpha">(logz4::Level::Debug, "alpha debug");
        log_in<"alpha">(logz4::Level::Trace, "alpha trace");
        log_in<"beta">(logz4::Level::Info, "beta info");
        log::info("anonymous info");
        assert(logger.text == "[debug] (alpha) alpha debug\n");
        assert(ALPHA.own_min_level() == logz4::Level::Debug);
    }

    // ...or stricter, and clearing it hands the domain back to the global.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        ALPHA.set_min_level(logz4::Level::Error);
        log_in<"alpha">(logz4::Level::Warn, "held back");
        log_in<"beta">(logz4::Level::Warn, "beta warn");
        ALPHA.clear_min_level();
        log_in<"alpha">(logz4::Level::Warn, "let through");
        assert(logger.text == "[warn] (beta) beta warn\n[warn] (alpha) let through\n");
    }

    // Every domain is in the registry, found by the name it was declared
    // with, whether or not it has logged anything yet.
    {
        reset();
        assert(logz4::Domain::find("alpha") == &ALPHA);
        assert(logz4::Domain::find("beta") == &BETA);
        assert(logz4::Domain::find("alph") == nullptr);
        assert(logz4::Domain::find("") == nullptr);
        auto seen = usize{0};
        for (auto const &domain: logz4::Domain::all()) {
            assert(domain.name() != nullptr);
            ++seen;
        }
        // alpha, beta, and the kshell of the LogDomain tests below: a domain
        // named only as a LogDomain template argument is registered too.
        assert(seen == 3);
        assert(logz4::Domain::find("kshell") == &logz4::Domain::NAMED<"kshell">);

        // What the console does with `log level alpha debug`.
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_min_level(logz4::Level::Error);
        logz4::Domain::find("alpha")->set_min_level(logz4::Level::Debug);
        log_in<"alpha">(logz4::Level::Debug, "through the registry");
        assert(logger.text == "[debug] (alpha) through the registry\n");
    }

    // A ring dump can be narrowed to one domain; the full dump still
    // carries every line, anonymous ones included.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log_in<"alpha">(logz4::Level::Info, "a1");
        log_in<"beta">(logz4::Level::Info, "b1");
        log::info("n1");
        log_in<"alpha">(logz4::Level::Warn, "a2");

        CaptureLogger only_alpha;
        assert(logz4::ring::dump_to(only_alpha, ALPHA) == 2);
        assert(only_alpha.text == "[info] (alpha) a1\n[warn] (alpha) a2\n");

        CaptureLogger all;
        assert(logz4::ring::dump_to(all) == 4);

        logger.text.clear();
        logz4::dump_recent(BETA);
        assert(logger.text == "[info] (beta) b1\n");
    }

    // A LogDomain scope puts the free functions' lines into its domain, and
    // leaving it puts them back -- the shape the feature was asked for in.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        {
            logz4::LogDomain<"kshell"> domain;
            log::trace("Heelo");
        }
        log::trace("Workd");
        assert(logger.text == "[trace] (kshell) Heelo\n[trace] Workd\n");
    }

    // Scopes nest; each one hands back the one it replaced.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        {
            logz4::LogDomain<"alpha"> outer;
            log::info("1");
            {
                logz4::LogDomain<"beta"> inner;
                log::info("2");
            }
            log::info("3");
        }
        log::info("4");
        assert(logger.text == "[info] (alpha) 1\n[info] (beta) 2\n[info] (alpha) 3\n[info] 4\n");
        assert(logz4::current_domain() == nullptr);
    }

    // A line in a scope is filtered at the scope's domain floor, and lands in
    // the ring under that domain.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        logz4::set_min_level(logz4::Level::Error);
        ALPHA.set_min_level(logz4::Level::Debug);
        {
            logz4::LogDomain<"alpha"> domain;
            log::debug("in scope");
        }
        log::debug("out of scope");
        assert(logger.text == "[debug] (alpha) in scope\n");

        CaptureLogger only_alpha;
        assert(logz4::ring::dump_to(only_alpha, ALPHA) == 1);
    }

    // Leaving restores the slot the guard wrote on the way in, not whichever
    // slot the context has by then: the kernel installs its per-thread hook
    // while boot is already running, possibly inside a scope.
    {
        reset();
        logz4::set_domain_slot(slot_a);
        {
            logz4::LogDomain<"alpha"> domain;
            assert(SLOT_A == &ALPHA);
            logz4::set_domain_slot(slot_b);
            assert(logz4::current_domain() == nullptr);
        }
        assert(SLOT_A == nullptr);
        assert(SLOT_B == nullptr);
        // Leave a hook installed that reset() can clear; the image's own
        // default slot is private to domain.cpp.
        logz4::set_domain_slot(slot_a);
    }

    {
        auto level = logz4::Level::Info;
        assert(logz4::parse_level("trace", level));
        assert(level == logz4::Level::Trace);
        assert(logz4::parse_level("error", level));
        assert(level == logz4::Level::Error);
        assert(!logz4::parse_level("nope", level));
        assert(std::string_view(logz4::level_name(logz4::Level::Warn)) == "warn");
    }

    // AppendGuardHooks bracket every ring::append() / try_append() with
    // balanced enter/leave calls and propagate the saved state token.
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);

        static usize ENTERS = 0;
        static usize LEAVES = 0;
        static usize LAST_LEFT_STATE = 0;
        ENTERS = 0;
        LEAVES = 0;
        LAST_LEFT_STATE = 0;

        logz4::ring::set_append_guard({
            .enter = []() -> usize {
                ++ENTERS;
                return 0xA5A5u + ENTERS;
            },
            .leave = [](usize const state) -> void {
                ++LEAVES;
                LAST_LEFT_STATE = state;
            },
        });

        log::info("guarded one");
        assert(ENTERS == 1 && LEAVES == 1 && LAST_LEFT_STATE == 0xA5A6u);
        assert(logz4::ring::try_append("direct\n", 7, 0, 0, logz4::Level::Info, nullptr));
        assert(ENTERS == 2 && LEAVES == 2 && LAST_LEFT_STATE == 0xA5A7u);

        // Even when a slot is wedged in SlotState::Writing, try_append() does
        // not spin and still balances leave().
        auto const wedged = logz4::ring::wedge_next_slot_for_test();
        assert(!logz4::ring::try_append("skipped\n", 8, 0, 0, logz4::Level::Error, nullptr));
        assert(ENTERS == 3 && LEAVES == 3 && LAST_LEFT_STATE == 0xA5A8u);
        logz4::ring::unwedge_slot_for_test(wedged);

        logz4::ring::set_append_guard({});
    }

    // Panic-mode bypass: a halted CPU holding SlotState::Writing on the next
    // slot must never deadlock panic logging; the line still reaches the
    // sink's direct panic path (and emergency_write when no logger is set).
    {
        reset();
        logger = CaptureLogger{};
        logz4::set_global_logger(logger);
        log::info("before panic");

        auto const wedged = logz4::ring::wedge_next_slot_for_test();
        logz4::enter_panic_mode();

        log::error("panic while slot wedged");
        assert(logger.panic_writes == 1);
        assert(logger.panic_text == "[error] panic while slot wedged\n");
        assert(logger.writes == 1);

        // The next ticket lands on the following slot, which is free: it still
        // enters the ring AND goes through write_panic().
        log::error("second panic line");
        assert(logger.panic_writes == 2);
        assert(logger.panic_text.find("[error] second panic line\n") != std::string::npos);

        // Replaying the ring skips the wedged slot without hanging and
        // preserves the committed lines around it.
        CaptureLogger dump;
        assert(logz4::ring::dump_to(dump) == 2);
        assert(dump.text == "[info] before panic\n[error] second panic line\n");

        logz4::ring::unwedge_slot_for_test(wedged);
        logz4::reset_panic_mode_for_test();
    }

    return 0;
}
