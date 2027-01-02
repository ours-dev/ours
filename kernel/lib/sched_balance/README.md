# sched_balance

Pure work-stealing knob definitions (`Knob`, `KnobInfo`) and load-pulling budget arithmetic (`pull_amount()`, `PullBudget<Load>`). Header-only and decoupled from both scheduling topology (`sched_domain`) and runtime storage (`ours::task::StealPolicy`).

## Layout

    include/sched_balance/   the public header, reached as <sched_balance/...>; header-only
    test/                    host-side unit tests built with googletest

## Building and testing

The library is `//kernel/lib/sched_balance`; its headers alone are
`//kernel/lib/sched_balance:headers`. Tests live under
`//kernel/lib/sched_balance/test` and run on the host.
