# sched_checker

The scheduler's sanity checker: whether a CPU stays idle while a thread that may run there waits on another. It looks once a second, watches each pair of CPUs it suspects for 100 ms, and counts what lasted. It moves no thread. The judgement of one suspect is pure; the scheduler gives the facts (`ours::task`).

On the kernel shell, `schedcheck on`, `schedcheck off` and `schedcheck status`; it is off at boot.

## Layout

    include/sched_checker/   the public headers, reached as <sched_checker/...>
    src/                     the checker: its timer, suspects and counters; kernel-only
    test/                    host-side unit tests built with googletest

## Building and testing

The library is `//kernel/lib/sched_checker`; the count log alone is
`//kernel/lib/sched_checker:count_log` and the judgement alone is
`//kernel/lib/sched_checker:judge`. Its host tests live under `//kernel/lib/sched_checker/test`, the
kernel's are the `SchedChecker` suite.
