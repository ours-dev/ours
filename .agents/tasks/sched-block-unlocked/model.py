#!/usr/bin/env python3
"""Explores every interleaving of a block that lets go of its PI lock before it enters the
scheduler, as DESIGN.md beside this file has it.

Two CPUs switch between two threads that are preempted, block, exit and are stolen, in any order,
for ever. Beside them run the others of a scenario: a waker, a wake from an interrupt on one of the
two CPUs, a kill, a change of weight, a change of affinity, a reaper. One step is one atomic access,
or one section under a lock in which nothing is waited for. A spin is a step that is not enabled
until what it waits for holds. Sequential consistency is assumed.

It checks, in every reachable state:
  - no CPU switches onto a stack another CPU is on, and no freed thread is on a stack;
  - a pick never finds a queued thread that has `on_cpu` set;
  - what a run queue counts as its weight is the weight of the threads on it;
  - no thread stays blocked with a kill pending that nobody is delivering;
  - with no affinity change under way, a queued thread is on a CPU its affinity names;
and that every actor can still finish what it started: a state from which it cannot is a deadlock.

A departure takes one rule of the design away or puts another in its place, and CHECKS says what must
come of it. With no argument all of CHECKS runs, in parallel, and the exit status says whether each
came out as it should; --deep adds three actors at once, and three threads.

    python3 .agents/tasks/sched-block-unlocked/model.py [--jobs N] [--deep]
    python3 .agents/tasks/sched-block-unlocked/model.py --trace SCENARIO:DEPARTURE[+DEPARTURE]
"""
import argparse
import multiprocessing
import sys
from collections import deque

CPUS = (0, 1)
WAKER, KILL, WEIGHT, AFFINITY, REAPER, IRQ = "waker", "kill", "weight", "affinity", "reaper", "irq"
BOTH = 3

# A thread. st: run, ready, blocked, dead, free. place: q (waits on cpu), cur (runs there), moving
# (in no queue, between two), off. pi: who holds its PI lock. counted by its cpu while q or cur.
ST, PLACE, CPU, ON_CPU, PI, MASK, WEIGHT_OF, KILLED = range(8)
# A CPU. stack: the thread whose stack it is on. irq: the thread its interrupt handler wakes.
PC, CUR, PREV, NEXT, STACK, ARG, IRQ_PC, IRQ_THREAD, IRQ_DST = range(9)
# Another actor: pc, thread, argument, run queue, destination.
A_PC, A_THREAD, A_ARG, A_SRC, A_DST = range(5)

# Who runs beside the two CPUs. EXITS lets threads exit too. DELAYED lets a thread that blocks stay
# in its queue until a pick meets it, as SCHED_DELAY_DEQUEUE does; nothing wakes one here, since the
# scheduler has no wake for one in place yet.
EXITS, DELAYED = "exits", "delayed"
SWITCHES = (IRQ, EXITS, DELAYED)
SCENARIOS = {
    "wake": (WAKER, IRQ),
    "kill": (WAKER, KILL),
    "weight": (WAKER, WEIGHT),
    "affinity": (WAKER, AFFINITY),
    "reap": (WAKER, REAPER, EXITS),
    "dying": (WEIGHT, REAPER, EXITS),
    "delayed": (WEIGHT, DELAYED),
    # For --deep: three at once.
    "wake+kill": (WAKER, KILL, IRQ),
    "wake+weight": (WAKER, WEIGHT, IRQ),
    "kill+weight": (WAKER, KILL, WEIGHT),
    "affinity+weight": (WAKER, AFFINITY, WEIGHT),
    "affinity+reap": (WAKER, AFFINITY, REAPER, EXITS),
}

# Scenario, departures, whether every check holds.
CHECKS = [(name, (), True) for name in SCENARIOS if "+" not in name] + [
    # Each rule is needed.
    ("wake", ("wake-no-wait",), False),        # a waker does not wait for on_cpu
    ("wake", ("interrupts-on",), False),       # interrupts on between the release and the switch
    ("kill", ("check-before-lock",), False),   # the kill is looked for before the lock is taken
    ("weight", ("weight-by-state",), False),   # a blocked thread is taken to be on no run queue
    ("affinity", ("steal-no-skip",), False),   # a steal takes a thread that has on_cpu set
    ("affinity", ("move-no-wait",), False),    # a mover does not wait for on_cpu
    ("reap", ("reap-no-wait",), False),        # a reaper does not wait for on_cpu
    # The other rule for a weight: wait until a blocked thread is off its CPU.
    ("weight", ("weight-waits",), True),
    ("delayed", ("weight-waits",), False),
    # The code before the change: the lock is held from the reason to the switch, and an exit lets
    # go of it before that already.
    ("weight", ("held", "weight-by-state"), True),
    ("dying", ("held", "weight-by-state"), False),
]
DEEP = [(name, 2) for name in SCENARIOS if "+" in name] + [("wake", 3), ("kill", 3), ("reap", 3)]


class Violation(Exception):
    pass


class State:
    """A state being changed; freeze() is what the search stores."""
    __slots__ = ("threads", "cpus", "rqs", "sums", "others")

    def __init__(self, frozen):
        threads, cpus, rqs, sums, others = frozen
        self.threads = [list(t) for t in threads]
        self.cpus = [list(c) for c in cpus]
        self.rqs, self.sums = list(rqs), list(sums)
        self.others = [list(o) for o in others]

    def freeze(self):
        return (tuple(map(tuple, self.threads)), tuple(map(tuple, self.cpus)), tuple(self.rqs),
                tuple(self.sums), tuple(map(tuple, self.others)))

    def leave(self, i):
        """|i| is counted no longer on its CPU."""
        self.sums[self.threads[i][CPU]] -= self.threads[i][WEIGHT_OF]

    def join(self, i, cpu):
        """|i| waits on |cpu|, under its run queue lock."""
        t = self.threads[i]
        t[PLACE], t[CPU] = "q", cpu
        self.sums[cpu] += t[WEIGHT_OF]


def allowed(mask):
    return [c for c in CPUS if mask & (1 << c)]


def initial(num_threads, actors):
    threads = tuple(("ready", "q", 0, False, None, BOTH, 1, False) for _ in range(num_threads))
    cpus = tuple(("run", None, None, None, None, None, None, None, None) for _ in CPUS)
    others = tuple(("rest", None, None, None, None) for a in actors if a not in SWITCHES)
    return (threads, cpus, (None, None), (num_threads, 0), others)


def irq_steps(s, me, gone):
    """A timeout that fires on |me| and wakes a thread, as handle_timeout() does."""
    threads, cpus, rqs, _, _ = s
    c = cpus[me]
    who = ("irq", me)
    if c[IRQ_PC] is None:
        interruptible = c[PC] == "run" or ("interrupts-on" in gone and c[PC] == "reschedule")
        if interruptible:
            for i, t in enumerate(threads):
                if t[ST] == "blocked":
                    n = State(s)
                    n.cpus[me][IRQ_PC], n.cpus[me][IRQ_THREAD] = "lock", i
                    yield "interrupt", n
        return
    i = c[IRQ_THREAD]
    t = threads[i]
    n = State(s)
    m = n.cpus[me]
    if c[IRQ_PC] == "lock":
        if t[PI] is None:
            if t[ST] == "blocked":
                n.threads[i][PI], m[IRQ_PC] = who, "wait"
            else:
                m[IRQ_PC] = m[IRQ_THREAD] = None
            yield "irq-lock-pi", n
    elif c[IRQ_PC] == "wait":
        if "wake-no-wait" in gone or not t[ON_CPU]:
            for dst in allowed(t[MASK]):
                n = State(s)
                n.cpus[me][IRQ_PC], n.cpus[me][IRQ_DST] = "insert", dst
                yield "irq-select", n
    elif rqs[c[IRQ_DST]] is None:
        n.threads[i][ST], n.threads[i][PI] = "ready", None
        n.join(i, c[IRQ_DST])
        m[IRQ_PC] = m[IRQ_THREAD] = m[IRQ_DST] = None
        yield "irq-insert", n


def cpu_steps(s, me, gone, actors):
    threads, cpus, rqs, _, _ = s
    c = cpus[me]
    if IRQ in actors:
        yield from irq_steps(s, me, gone)
        if c[IRQ_PC] is not None:
            return
    pc, cur = c[PC], c[CUR]

    if pc == "run":
        # A preemption, a yield, or the idle thread looking for work.
        n = State(s)
        n.cpus[me][PC] = "reschedule"
        yield "preempt", n
        if cur is not None:
            t = threads[cur]
            if "check-before-lock" in gone:
                n = State(s)
                if t[KILLED]:
                    n.threads[cur][KILLED] = False
                else:
                    n.cpus[me][PC] = "checked"
                yield "look-for-kill", n
            elif t[PI] is None:
                # Under the PI lock, which is let go of in the same step: nothing is waited for
                # with it held. Interrupts stay off from here to the switch.
                n = State(s)
                if t[KILLED]:
                    n.threads[cur][KILLED] = False
                    yield "take-kill", n
                else:
                    n.threads[cur][ST], n.cpus[me][PC] = "blocked", "reschedule"
                    if "held" in gone:
                        n.threads[cur][PI] = ("cpu", me)
                    yield "block", n
            if EXITS in actors and t[PI] is None:
                n = State(s)
                n.threads[cur][ST], n.cpus[me][PC] = "dead", "reschedule"
                yield "exit", n
        else:
            for i, t in enumerate(threads):
                if t[PLACE] == "q" and t[CPU] != me and t[MASK] & (1 << me):
                    n = State(s)
                    n.cpus[me][PC], n.cpus[me][ARG] = "steal", (i, t[CPU])
                    yield "steal-choose", n

    elif pc == "checked":
        if threads[cur][PI] is None:
            n = State(s)
            n.threads[cur][ST], n.cpus[me][PC] = "blocked", "reschedule"
            yield "block", n

    elif pc == "steal":
        i, victim = c[ARG]
        t = threads[i]
        if rqs[victim] is None:
            n = State(s)
            if (t[PLACE] == "q" and t[CPU] == victim and t[ST] == "ready" and t[MASK] & (1 << me)
                    and ("steal-no-skip" in gone or not t[ON_CPU])):
                n.leave(i)
                n.threads[i][PLACE], n.cpus[me][PC] = "moving", "steal-insert"
            else:
                n.cpus[me][PC], n.cpus[me][ARG] = "run", None
            yield "steal-detach", n

    elif pc == "steal-insert":
        if rqs[me] is None:
            n = State(s)
            n.join(c[ARG][0], me)
            n.cpus[me][PC], n.cpus[me][ARG] = "run", None
            yield "steal-attach", n

    elif pc == "reschedule":
        if rqs[me] is not None:
            return
        # Whether it blocks is its own state, which nobody else writes while it has on_cpu.
        blocks = cur is not None and threads[cur][ST] != "run"
        candidates = [i for i, t in enumerate(threads) if t[PLACE] == "q" and t[CPU] == me]
        leaving = False
        if cur is not None and not blocks:
            if threads[cur][MASK] & (1 << me):
                candidates.append(cur)
            else:
                leaving = True
        for nxt in candidates or [None]:
            n = State(s)
            m = n.cpus[me]
            if nxt is not None and threads[nxt][ST] == "blocked":
                # Its dequeue was delayed until now; the pick looks again.
                n.leave(nxt)
                n.threads[nxt][PLACE] = "off"
                yield "dequeue-delayed", n
                continue
            if nxt == cur:
                m[PC] = "run"
                yield "pick-same", n
                continue
            if cur is not None:
                p = n.threads[cur]
                if blocks:
                    if p[PI] == ("cpu", me):
                        p[PI] = None
                    n.leave(cur)
                    p[PLACE] = "off"
                elif leaving:
                    n.leave(cur)
                    p[ST], p[PLACE] = "ready", "moving"
                else:
                    p[ST], p[PLACE] = "ready", "q"
            if nxt is not None:
                t = n.threads[nxt]
                if t[ON_CPU]:
                    raise Violation(f"cpu{me} picked thread {nxt} while it is on a CPU")
                t[ST], t[PLACE], t[ON_CPU] = "run", "cur", True
            m[PC], m[PREV], m[NEXT], m[ARG] = "switch", cur, nxt, "leaving" if leaving else None
            yield "pick", n
            if blocks and DELAYED in actors and threads[cur][ST] == "blocked":
                n.join(cur, me)
                yield "pick-delaying", n

    elif pc == "switch":
        nxt = c[NEXT]
        if nxt is not None:
            if threads[nxt][ST] == "free":
                raise Violation(f"cpu{me} switched to freed thread {nxt}")
            if cpus[1 - me][STACK] == nxt:
                raise Violation(f"cpu{me} switched onto thread {nxt}'s stack, which "
                                f"cpu{1 - me} is still on")
        n = State(s)
        m = n.cpus[me]
        m[STACK], m[CUR], m[PC] = nxt, nxt, "clear"
        yield "switch", n

    elif pc == "clear":
        n = State(s)
        m = n.cpus[me]
        if c[PREV] is not None:
            n.threads[c[PREV]][ON_CPU] = False
        m[PC], m[NEXT] = "place", None
        if c[ARG] != "leaving":
            m[PC], m[PREV] = "run", None
        yield "clear-on-cpu", n

    elif pc == "place":
        for dst in allowed(threads[c[PREV]][MASK]):
            if rqs[dst] is None:
                n = State(s)
                m = n.cpus[me]
                n.join(c[PREV], dst)
                m[PC], m[PREV], m[ARG] = "run", None, None
                yield "place", n


def wake_steps(s, k, kind, gone):
    """A waker, or a kill, which leaves its signal and wakes the thread if it is blocked."""
    threads, _, rqs, _, others = s
    a = others[k]
    if a[A_PC] == "rest":
        for i, t in enumerate(threads):
            if t[PI] is not None:
                continue
            if kind == WAKER and t[ST] == "blocked":
                n = State(s)
                n.threads[i][PI], n.others[k][:2] = kind, ["wait", i]
                yield "lock-pi", n
            elif kind == KILL and t[ST] not in ("dead", "free") and not t[KILLED]:
                n = State(s)
                n.threads[i][KILLED] = True
                if t[ST] == "blocked":
                    n.threads[i][PI], n.others[k][:2] = kind, ["wait", i]
                yield "signal", n
        return
    i = a[A_THREAD]
    t = threads[i]
    if a[A_PC] == "wait":
        if "wake-no-wait" in gone or not t[ON_CPU]:
            for dst in allowed(t[MASK]):
                n = State(s)
                n.others[k][A_PC], n.others[k][A_DST] = "insert", dst
                yield "select", n
    elif rqs[a[A_DST]] is None:
        n = State(s)
        n.threads[i][ST], n.threads[i][PI] = "ready", None
        n.join(i, a[A_DST])
        n.others[k] = ["rest", None, None, None, None]
        yield "insert", n


def weight_steps(s, k, gone):
    """A thread's weight changes: an edge of the inheritance graph comes or goes."""
    threads, _, rqs, _, others = s
    a = others[k]
    if a[A_PC] == "rest":
        for i, t in enumerate(threads):
            if t[PI] is None and t[ST] != "free":
                n = State(s)
                n.threads[i][PI], n.others[k][:2] = WEIGHT, ["change", i]
                yield "lock-pi", n
        return
    i = a[A_THREAD]
    t = threads[i]
    asleep = t[ST] not in ("run", "ready")
    n = State(s)

    def write(counted):
        old, new = t[WEIGHT_OF], 3 - t[WEIGHT_OF]
        if counted:
            n.sums[t[CPU]] += new - old
        n.threads[i][WEIGHT_OF], n.threads[i][PI] = new, None
        n.others[k] = ["rest", None, None, None, None]

    if asleep and "weight-by-state" in gone:
        write(False)
        yield "write", n
    elif asleep and "weight-waits" in gone:
        if not t[ON_CPU]:
            write(False)
            yield "write", n
    elif t[PLACE] != "moving" and rqs[t[CPU]] is None:
        # Under the run queue lock of the CPU it names, where being on that queue is not in doubt.
        write(t[PLACE] in ("q", "cur"))
        yield "write", n


def affinity_steps(s, k, gone):
    threads, _, rqs, _, others = s
    a = others[k]
    i, src = a[A_THREAD], a[A_SRC]
    n = State(s)
    b = n.others[k]

    def done():
        n.threads[i][PI] = None
        n.others[k] = ["rest", None, None, None, None]

    if a[A_PC] == "rest":
        for i, t in enumerate(threads):
            if t[PI] is None and t[ST] != "free":
                for mask in (1, 2, BOTH):
                    if mask != t[MASK]:
                        n = State(s)
                        n.threads[i][PI], n.others[k][:3] = AFFINITY, ["look", i, mask]
                        yield "lock-pi", n
        return
    t = threads[i]
    if a[A_PC] == "look":
        n.threads[i][MASK] = a[A_ARG]
        if t[ST] in ("run", "ready"):
            b[A_PC], b[A_SRC] = "lock", t[CPU]
        else:
            done()
        yield "look", n
    elif a[A_PC] == "lock":
        if rqs[src] is None:
            if t[PLACE] == "moving" or t[CPU] != src:
                b[A_SRC] = t[CPU]
                if t[CPU] == src:
                    return
            elif t[PLACE] == "q" and not a[A_ARG] & (1 << src):
                n.rqs[src], b[A_PC] = AFFINITY, "wait"
            else:
                done()
            yield "check", n
    elif a[A_PC] == "wait":
        # The one wait for on_cpu made with a run queue lock held.
        if "move-no-wait" in gone or not t[ON_CPU]:
            n.leave(i)
            n.threads[i][PLACE], n.rqs[src], b[A_PC] = "moving", None, "insert"
            yield "detach", n
    else:
        for dst in allowed(t[MASK]):
            if rqs[dst] is None:
                n = State(s)
                n.join(i, dst)
                n.threads[i][PI] = None
                n.others[k] = ["rest", None, None, None, None]
                yield "insert", n


def reaper_steps(s, k, gone):
    threads, cpus, _, _, others = s
    if others[k][A_PC] == "rest":
        for i, t in enumerate(threads):
            if t[ST] == "dead" and t[PI] is None:
                n = State(s)
                n.others[k][:2] = ["wait", i]
                yield "choose", n
        return
    i = others[k][A_THREAD]
    if threads[i][PI] is None and ("reap-no-wait" in gone or not threads[i][ON_CPU]):
        if any(c[STACK] == i for c in cpus):
            raise Violation(f"the reaper freed thread {i} with a CPU on its stack")
        # Reaped, then spawned again, so that the run does not come to an end.
        n = State(s)
        n.threads[i] = ["ready", "q", 0, False, None, BOTH, 1, False]
        n.sums[0] += 1
        n.others[k] = ["rest", None, None, None, None]
        yield "reap", n


def successors(s, actors, gone):
    for cpu in CPUS:
        for label, n in cpu_steps(s, cpu, gone, actors):
            yield f"cpu{cpu}", label, n.freeze()
    others = [a for a in actors if a not in SWITCHES]
    for k, actor in enumerate(others):
        if actor in (WAKER, KILL):
            steps = wake_steps(s, k, actor, gone)
        elif actor == WEIGHT:
            steps = weight_steps(s, k, gone)
        elif actor == AFFINITY:
            steps = affinity_steps(s, k, gone)
        else:
            steps = reaper_steps(s, k, gone)
        for label, n in steps:
            yield actor, label, n.freeze()


def check_state(s, actors):
    threads, _, _, sums, others = s
    for cpu in CPUS:
        on_it = sum(t[WEIGHT_OF] for t in threads if t[PLACE] in ("q", "cur") and t[CPU] == cpu)
        if on_it != sums[cpu]:
            raise Violation(f"cpu{cpu} counts a weight of {sums[cpu]} and holds {on_it}")
    for i, t in enumerate(threads):
        if t[KILLED] and t[ST] == "blocked" and t[PI] is None:
            raise Violation(f"thread {i} is blocked with a kill pending")
    if AFFINITY in actors and others[actors.index(AFFINITY)][A_PC] == "rest":
        for i, t in enumerate(threads):
            if t[PLACE] == "q" and not t[MASK] & (1 << t[CPU]):
                raise Violation(f"thread {i} is queued on a CPU its affinity does not name")


def explore(num_threads, actors, gone):
    start = initial(num_threads, actors)
    ids, states, parents, back = {start: 0}, [start], [None], [[]]
    queue = deque([0])

    def trace(at):
        steps = []
        while parents[at] is not None:
            at, actor, label = parents[at]
            steps.append(f"{actor}: {label}")
        return steps[::-1]

    while queue:
        here = queue.popleft()
        s = states[here]
        try:
            check_state(s, actors)
            for actor, label, n in successors(s, actors, gone):
                at = ids.get(n)
                if at is None:
                    at = ids[n] = len(states)
                    states.append(n)
                    parents.append((here, actor, label))
                    back.append([])
                    queue.append(at)
                back[at].append(here)
        except Violation as v:
            return len(states), str(v), trace(here)

    rests = [(f"cpu{c}", lambda s, c=c: s[1][c][PC] == "run" and s[1][c][IRQ_PC] is None)
             for c in CPUS]
    rests += [(a, lambda s, k=k: s[4][k][A_PC] == "rest")
              for k, a in enumerate(x for x in actors if x not in SWITCHES)]
    for name, at_rest in rests:
        can = bytearray(len(states))
        todo = [i for i, s in enumerate(states) if at_rest(s)]
        for i in todo:
            can[i] = 1
        while todo:
            for j in back[todo.pop()]:
                if not can[j]:
                    can[j] = 1
                    todo.append(j)
        stuck = can.find(0)
        if stuck >= 0:
            return len(states), f"{name} can never finish", trace(stuck)
    return len(states), None, []


def run(job):
    scenario, gone, _, threads = job
    return job, explore(threads, SCENARIOS[scenario], gone)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--deep", action="store_true")
    parser.add_argument("--trace", metavar="SCENARIO:DEPARTURE",
                        help="run this one alone and print the steps that lead to its failure")
    args = parser.parse_args()

    if args.trace:
        scenario, _, gone = args.trace.partition(":")
        count, problem, steps = explore(2, SCENARIOS[scenario], tuple(filter(None, gone.split("+"))))
        print(f"{args.trace}: {problem or 'ok'} ({count} states)")
        for step in steps:
            print(f"  {step}")
        return 0

    jobs = [(*check, 2) for check in CHECKS]
    if args.deep:
        jobs += [(scenario, (), True, threads) for scenario, threads in DEEP]
    good = True
    with multiprocessing.Pool(args.jobs) as pool:
        for job, (count, problem, _) in pool.imap(run, jobs, chunksize=1):
            scenario, gone, holds, threads = job
            as_expected = (problem is None) == holds
            good &= as_expected
            print(f"{'  ' if as_expected else '!!'} {scenario:15} {threads} threads  "
                  f"{'+'.join(gone) or 'the design':22} {count:8} states  {problem or 'ok'}",
                  flush=True)
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
