# sched_domain

Hierarchical CPU scheduling domains (`SchedDomain`) and shared circular peer-group rings (`SchedGroup`), ordered from innermost (`Smt`, `Llc`, `Package`) to outermost (`Numa`). Pure topology only; policy thresholds and load-balancing budgets live in `ours::task`.

## Layout

    include/sched_domain/   the one public header, reached as <sched_domain/...>; header-only
    test/                   host-side unit tests built with googletest

## Building and testing

The library is `//kernel/lib/sched_domain`; its headers alone are
`//kernel/lib/sched_domain:headers`. Tests live under
`//kernel/lib/sched_domain/test` and run on the host.
