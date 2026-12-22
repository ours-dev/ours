# kernel-task-sched outstanding repairs

## 1. Fair keeps a thread's lag in virtual time when its weight changes, so the service it stands for changes with the weight

**Severity**
Medium: under Fair only, which is not the default discipline. Priority inheritance changes a weight at every contended `Mutex`, and every thread on that run queue pays or gains.

**Symptom**
Under `sched_normal_discipline = "fair"`, in the `2-medium` case of `inversion.bench` the high thread runs 31 ms after the `Mutex` was handed to it, and 6 ms after it in `2-medium-boost-mid` (medians), instead of 0.1 ms. The figures and the samples are stage 5 of `docs/perf/261215/priority-inversion.md`. The defect is older than that stage: before it Fair's pick left the running thread out, which hid the wait.

**Cause**
A lag is virtual time, and the service it stands for is that time multiplied by the weight. `Fair::update_vlag()` records the virtual time, and `Fair::adjust_vlag()` places the thread with the same number at whatever weight it has by then. The lags of a run queue, each multiplied by its weight, always add up to zero, so what one thread wins by it the others lose.

One round of `2-medium`, from a trace of every pick, removal and placement on that CPU (a temporary build). Weights are in thousandths of the middle one, lags in ms of virtual time:

| time, ms | event | low thread | high thread |
|---|---|---|---|
| 0.00 | the high thread runs and asks for the `Mutex` | weight 197, lag +7.1 | weight 5071, lag +0.2 |
| 0.04 | the low thread inherits its weight and is placed again | weight 5268, lag +7.1: owed 27 times the service | lag -5.1 |
| 0.05 | the high thread parks | | takes the lag of -5.1 along |
| 433.37 | the low thread has let go, and the high one is placed | weight 197 | lag -5.1: owes, so it may not run |
| 433.39 | a medium thread is picked | | |
| 472.14 | the high thread is owed service again and runs | | lag +0.3 |

The high thread had run for 0.05 ms in all. What it owes is what the low thread was given for nothing.

A parked thread whose weight changes has the same defect: `Scheduler::Pi::common()` only records the new profile, and the lag taken at the old weight is used at the new one when the thread wakes.

**Change**
In `fair.cpp` and `FairState`, which are the user's. Keep the lag as service, the virtual time multiplied by the weight it was taken at (`WeightedTime`), and divide by the thread's weight at the placement. A lag then means the same whatever happens to the weight between the two, parked or not. The bound in `update_vlag()` gets simpler with it: a request is one slice of service at every weight.

Ruled out: scaling the lag in `Scheduler::Pi::common()` by the old and the new weight. It would put a rule of one discipline into the code all of them share, and the parked thread needs it a second time.

A scratch build that scales the lag on `EnqueueOptions::Restore` alone, one boot of 10 rounds: `h handoff` at the median 0.13 ms in `2-medium` and 0.15 in `2-medium-boost-mid`, against 32 and 9 in the build beside it. In 7 of the 10 rounds of `1-medium-boosted` it was 1.1 to 1.5 ms instead of 0.1, which was not looked into.

The deadline has the same question (item 4 of `docs/repairs/261216/kernel-task-sched.md`). Neither needs the other first.

**Reference**
Linux `reweight_entity()` and `rescale_entity()` (`kernel/sched/fair.c`, local checkout at `62cc90241548`): `se->vlag = div64_long(se->vlag * old_weight, weight)`, for an entity that is queued or not. The comment there proves that the weighted mean does not move then. Zircon `Scheduler::Pi::Common()` takes the thread out and queues it again (`Placement::Adjustment`); what that does to its start and finish time was not compared.

**Acceptance**
A ktest under Fair changes the weight of a waiting thread that has a lag, and sees the lags of the other threads unchanged and its own scaled by the old weight over the new. The same for a parked thread, seen when it wakes. `inversion.bench` under Fair: `h handoff` under 1 ms at the median in every case. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair` passes.
