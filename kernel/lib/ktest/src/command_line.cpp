/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The rules a `ktest` line must follow, in the order the command applies
// them. Each refusal's text is the host's contract: kshell_run.py judges a
// run by its error lines, and the change records pin them.
#include <ktest/command_line.hpp>

#include <utility>

namespace ktest {

namespace {

    constexpr std::string_view USAGE =
        "usage: ktest sel=<all|list|?|death|<filter>> [filter=<glob>] [name=value ...]";

} // namespace

CommandLine::CommandLine() {
    m_options.add<std::string_view>("sel").help(
        "all, list, ?, death, or a filter glob naming the tests to run");
    m_options.add<std::string_view>("filter").help("the filter of a sel=death run");
    m_options.add<u64>("shuffle")
        .defaults_to(DEFAULT_SHUFFLE_SEED)
        .parse(&parse_seed)
        .help("run the selection in a shuffled order, with this seed");
    m_options.add<u64>("repeat").help("run the selection this many times");
    m_options.add<std::string_view>("shard").help("run only shard M of N, as shard=M/N");
    // Every word the declarations did not claim belongs to the tests.
    m_options.pass_through();
}

auto CommandLine::plan(std::span<std::string_view const> const words)
    -> ustl::Option<Request const &> {
    m_parsed = m_options.parse(words);
    if (m_parsed.is_err()) {
        return refuse_rejection(m_parsed.unwrap_err());
    }
    auto const &values = m_parsed.unwrap();
    m_request = Request{};

    // Which selection the line named. A bare `ktest` is still sel=all: it is
    // what triage types, and what the older notes in docs/ record.
    auto const selection =
        values.has("sel") ? values.get<std::string_view>("sel") : std::string_view{"all"};
    auto const all_selected = selection == "all";

    // The words besides the selection: the list and death shapes are rules
    // about what comes with the selection, and the options table holds
    // exactly these words. A line longer than the console allows was already
    // refused by the parse.
    auto other_words = words.size();
    if (values.has("sel")) {
        other_words -= 1;
    }
    if (other_words > MAX_RUN_OPTIONS) {
        return refuse("at most {} options, got {}", MAX_RUN_OPTIONS, other_words);
    }

    // The runner's own options belong to the all-selection alone: a run that
    // asked for a part of the registry asked for it as it stands.
    auto const runner_word = values.has("shuffle") || values.has("repeat") || values.has("shard");
    if (runner_word && !all_selected) {
        return refuse("shuffle, repeat and shard need \"ktest sel=all\"");
    }

    // The list selections print the registry and take no other word.
    if (selection == "list" || selection == "?") {
        if (other_words != 0) {
            return refuse("ktest sel=list takes no options");
        }
        m_request.selection = Selection::List;
        return ustl::some_ref(std::as_const(m_request));
    }

    // The death selection is its own shape: one boot per test, the filter
    // word its own, and nothing of the live run's plan.
    if (selection == "death") {
        auto const carries_filter = values.has("filter");
        if (other_words != (carries_filter ? 1 : 0)) {
            return refuse("usage: ktest sel=death [filter=<glob>]");
        }
        m_request.selection = Selection::Death;
        if (carries_filter) {
            m_request.filter = values.get<std::string_view>("filter");
        }
        return ustl::some_ref(std::as_const(m_request));
    }

    // A live run. The runner's own words set the plan's fields; a bare
    // number that means a count -- repeat -- is checked here, where its word
    // is at hand, rather than in the builder, whose shapes are the
    // console's, not the run's.
    auto &plan = m_request.plan;
    plan.shuffle = values.has("shuffle");
    if (plan.shuffle) {
        plan.seed = values.get<u64>("shuffle");
    }
    if (values.has("repeat")) {
        auto const passes = values.get<u64>("repeat");
        if (passes == 0) {
            return refuse("repeat is not a count of at least 1: \"0\"");
        }
        plan.repeat = static_cast<usize>(passes);
    }
    if (values.has("shard")) {
        auto const word = values.get<std::string_view>("shard");
        auto const shard = Shard::parse(word);
        if (shard.is_err()) {
            return refuse("shard is not M/N with 0 <= M < N: \"{}\"", word);
        }
        plan.shard = shard.unwrap();
    }
    // Every word but the selection, the runner's own included: a test can
    // read back what shaped its run, and the OPTION lines list all of it.
    // The parse accepted every word, so each one splits.
    for (auto const token: words) {
        auto const word = gktl::parse_word(token);
        if (word.is_none() || word->name == "sel") {
            continue;
        }
        // The bound above leaves the table room; a refusal here would be
        // that bound drifting from the table's.
        if (!plan.options.add(word->name, word->value)) {
            return refuse("at most {} options, got {}", MAX_RUN_OPTIONS, other_words);
        }
    }

    // The filter a run selects with is the sel word itself when it names no
    // reserved selection: ktest sel=Ktest.* runs what matches.
    m_request.selection = Selection::Live;
    if (!all_selected) {
        m_request.filter = selection;
    }
    return ustl::some_ref(std::as_const(m_request));
}

auto CommandLine::refuse_rejection(gktl::Rejection const &rejection)
    -> ustl::Option<Request const &> {
    switch (rejection.fault) {
        case gktl::OptionFault::UnknownOption:
        case gktl::OptionFault::BadChoice:
        case gktl::OptionFault::MissingRequired:
            // Unreachable: the words the declarations did not claim are the
            // tests', nothing is required, and no option takes choices. They
            // stand in the switch so a fault the builder grows cannot pass
            // silently.
        case gktl::OptionFault::TooManyWords:
        case gktl::OptionFault::MalformedWord:
            return refuse("{}", USAGE);
        case gktl::OptionFault::BadValue:
            break;
    }
    // The builder's BadValue is the runner's own three option faults, named
    // by the option the word carried.
    if (rejection.name == "shuffle") {
        return refuse("shuffle seed is not a number: \"{}\"", rejection.word);
    }
    if (rejection.name == "repeat") {
        return refuse("repeat is not a count of at least 1: \"{}\"", rejection.word);
    }
    if (rejection.name == "shard") {
        return refuse("shard is not M/N with 0 <= M < N: \"{}\"", rejection.word);
    }
    return refuse("{}", USAGE);
}

} // namespace ktest
