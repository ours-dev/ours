# sched_checker

The scheduler's sanity checker: whether a CPU stays idle while a thread that may run there waits on another. The judgement of one suspect is pure; the scheduler gives the facts (`ours::task`).

## Layout

    include/sched_checker/   the public headers, reached as <sched_checker/...>
    test/                    host-side unit tests built with googletest

## Building and testing

The library is `//kernel/lib/sched_checker`. Tests live under `//kernel/lib/sched_checker/test` and
run on the host.
