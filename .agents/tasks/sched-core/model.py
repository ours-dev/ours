#!/usr/bin/env python3
"""Explores every interleaving of the context switch of DESIGN.md, step S5: `on_cpu` in place of
the PI lock handed across the switch.

Two CPUs and a few threads that are preempted, block, exit, are woken, stolen, given a new affinity
and reaped, in any order, for ever. One step is one atomic access or one section under a run queue
lock. A spin is a step that is not enabled until what it waits for holds. Sequential consistency is
assumed: what a memory order buys is argued in the code, not here.

It checks, in every reachable state:
  - no CPU switches onto a stack another CPU is still on, and no freed thread is on a stack;
  - a pick never finds a queued thread that has `on_cpu` set;
  - with no affinity change under way, a queued thread is on a CPU its affinity names;
and then, for each actor, that from every reachable state it can still finish what it started: a
state from which it cannot is a deadlock.

    python3 .agents/tasks/sched-core/model.py [--threads 2] [--mutate NAME]
"""
import argparse
import sys
from collections import deque

CPUS = (0, 1)
WAKER, AFFINITY, REAPER = 2, 3, 4
ACTORS = (0, 1, WAKER, AFFINITY, REAPER)
NAMES = ("cpu0", "cpu1", "waker", "affinity", "reaper")

# A thread. state: run, ready, blocked, dead, free. place: q (in the queue of cpu), cur, moving
# (in no queue), off. pi: who holds its PI lock. resumes_locked: it blocked holding its PI lock,
# so it takes it again when it runs.
ST, PLACE, CPU, ON_CPU, PI, MASK, RESUMES_LOCKED = range(7)
# A CPU. stack: the thread whose stack it is on, None for the idle thread.
PC, CUR, PREV, NEXT, BLOCKING, STACK, ARG, DST = range(8)

# Each takes one thing the design asks for away; the checks must then fail.
MUTATIONS = ("wake-no-wait", "steal-no-skip", "move-no-wait", "reap-no-wait",
             "pi-for-placing", "place-before-clear")


class Violation(Exception):
    pass


def freeze(s):
    return tuple(tuple(tuple(x) if isinstance(x, list) else x for x in part) for part in s)


def thaw(s):
    return [[list(x) if isinstance(x, tuple) else x for x in part] for part in s]


def initial(num_threads):
    threads = [["ready", "q", 0, False, None, 3, False] for _ in range(num_threads)]
    cpus = [["run", None, None, None, False, None, None, None] for _ in CPUS]
    rqs = [None, None]
    others = [["rest", None, None, None, None],   # waker: pc, thread, -, -, destination
              ["rest", None, None, None, None],   # affinity: pc, thread, mask, source, destination
              ["rest", None, None, None, None]]   # reaper: pc, thread
    return freeze((threads, cpus, rqs, others))


def allowed(mask):
    return [c for c in CPUS if mask & (1 << c)]


def cpu_steps(s, me, mutation):
    threads, cpus, rqs, _ = thaw(s)
    c = cpus[me]
    pc = c[PC]

    def out(t=threads, p=cpus, r=rqs):
        return freeze((t, p, r, [list(x) for x in s[3]]))

    def fresh():
        threads, cpus, rqs, _ = thaw(s)
        return threads, cpus, rqs, cpus[me]

    if pc == "run":
        # A preemption, a yield, or the idle thread looking for work: no PI lock.
        t2, p2, r2, c2 = fresh()
        c2[PC], c2[BLOCKING] = "want_rq", False
        yield "preempt", out(t2, p2, r2)
        # A block or an exit: under the thread's PI lock from the reason to the switch.
        cur = c[CUR]
        if cur is not None and threads[cur][PI] is None:
            for why in ("blocked", "dead"):
                t2, p2, r2, c2 = fresh()
                t2[cur][PI], t2[cur][ST] = me, why
                c2[PC], c2[BLOCKING] = "want_rq", True
                yield why, out(t2, p2, r2)
        # An idle CPU takes a thread that waits on the other.
        if cur is None:
            for i, t in enumerate(threads):
                if t[PLACE] == "q" and t[CPU] != me and t[MASK] & (1 << me):
                    t2, p2, r2, c2 = fresh()
                    c2[PC], c2[ARG] = "steal_lock", (i, t[CPU])
                    yield "steal-choose", out(t2, p2, r2)

    elif pc == "steal_lock":
        i, victim = c[ARG]
        if rqs[victim] is None:
            t = threads[i]
            ok = (t[PLACE] == "q" and t[CPU] == victim and t[MASK] & (1 << me)
                  and (mutation == "steal-no-skip" or not t[ON_CPU]))
            if ok:
                t[PLACE] = "moving"
                c[PC] = "steal_insert"
            else:
                c[PC], c[ARG] = "run", None
            yield "steal-detach", out()

    elif pc == "steal_insert":
        i, _victim = c[ARG]
        if rqs[me] is None:
            threads[i][PLACE], threads[i][CPU] = "q", me
            c[PC], c[ARG] = "run", None
            yield "steal-attach", out()

    elif pc == "want_rq":
        if rqs[me] is None:
            rqs[me] = me
            c[PC] = "pick"
            yield "lock-rq", out()

    elif pc == "pick":
        prev = c[CUR]
        candidates = [i for i, t in enumerate(threads) if t[PLACE] == "q" and t[CPU] == me]
        leaving = False
        if prev is not None and not c[BLOCKING]:
            if threads[prev][MASK] & (1 << me):
                candidates.append(prev)
            else:
                leaving = True
        for nxt in candidates or [None]:
            t2, p2, r2, c2 = fresh()
            if nxt == prev:
                r2[me] = None
                c2[PC], c2[BLOCKING] = "run", False
                yield "pick-same", out(t2, p2, r2)
                continue
            if prev is not None:
                if c[BLOCKING]:
                    t2[prev][PLACE] = "off"
                    t2[prev][RESUMES_LOCKED] = t2[prev][ST] == "blocked"
                else:
                    t2[prev][ST] = "ready"
                    t2[prev][PLACE] = "moving" if leaving else "q"
                    t2[prev][CPU] = me
            if nxt is not None:
                if t2[nxt][ON_CPU]:
                    raise Violation(f"{NAMES[me]} picked thread {nxt} while it is on a CPU")
                t2[nxt][ON_CPU], t2[nxt][ST] = True, "run"
                t2[nxt][PLACE], t2[nxt][CPU] = "cur", me
            c2[PC], c2[PREV], c2[NEXT] = "unlock", prev, nxt
            c2[ARG] = "leaving" if leaving else None
            yield "pick", out(t2, p2, r2)

    elif pc == "unlock":
        rqs[me] = None
        if c[BLOCKING] and c[PREV] is not None:
            threads[c[PREV]][PI] = None
        c[PC] = "switch"
        yield "unlock", out()

    elif pc == "switch":
        nxt = c[NEXT]
        if nxt is not None:
            if threads[nxt][ST] == "free":
                raise Violation(f"{NAMES[me]} switched to freed thread {nxt}")
            for other in CPUS:
                if other != me and cpus[other][STACK] == nxt:
                    raise Violation(f"{NAMES[me]} switched onto thread {nxt}'s stack, "
                                    f"which {NAMES[other]} is still on")
        c[STACK], c[CUR] = nxt, nxt
        c[PC] = "place" if mutation == "place-before-clear" else "clear"
        yield "switch", out()

    elif pc == "clear":
        if c[PREV] is not None:
            threads[c[PREV]][ON_CPU] = False
        c[PC] = "reacquire" if mutation == "place-before-clear" else "place"
        yield "clear-on-cpu", out()

    elif pc == "place":
        after = "clear" if mutation == "place-before-clear" else "reacquire"
        prev = c[PREV]
        if c[ARG] != "leaving":
            c[PC] = after
            yield "no-place", out()
            return
        if mutation == "pi-for-placing":
            if threads[prev][PI] is not None:
                return
            threads[prev][PI] = me
        for dst in allowed(threads[prev][MASK]):
            t2, p2, r2, c2 = fresh()
            if mutation == "pi-for-placing":
                t2[prev][PI] = me
            c2[PC], c2[DST] = "place_insert", dst
            yield "place-select", out(t2, p2, r2)

    elif pc == "place_insert":
        prev, dst = c[PREV], c[DST]
        if rqs[dst] is None:
            threads[prev][PLACE], threads[prev][CPU] = "q", dst
            if mutation == "pi-for-placing":
                threads[prev][PI] = None
            c[PC] = "clear" if mutation == "place-before-clear" else "reacquire"
            c[DST], c[ARG] = None, None
            yield "place-insert", out()

    elif pc == "reacquire":
        cur = c[CUR]
        if cur is not None and threads[cur][RESUMES_LOCKED]:
            if threads[cur][PI] is None:
                threads[cur][PI] = me
                threads[cur][RESUMES_LOCKED] = False
                c[PC] = "release"
                yield "relock", out()
        else:
            c[PC], c[PREV], c[NEXT], c[BLOCKING], c[ARG] = "run", None, None, False, None
            yield "resume", out()

    elif pc == "release":
        threads[c[CUR]][PI] = None
        c[PC], c[PREV], c[NEXT], c[BLOCKING], c[ARG] = "run", None, None, False, None
        yield "unlock-pi", out()


def waker_steps(s, mutation):
    threads, _, rqs, others = thaw(s)
    w = others[0]

    def out(t, r, o):
        return freeze((t, [list(x) for x in s[1]], r, o))

    def fresh():
        threads, _, rqs, others = thaw(s)
        return threads, rqs, others, others[0]

    if w[0] == "rest":
        for i, t in enumerate(threads):
            if t[ST] == "blocked" and t[PI] is None:
                t2, r2, o2, w2 = fresh()
                t2[i][PI] = WAKER
                w2[0], w2[1] = "wait", i
                yield "wake-lock-pi", out(t2, r2, o2)
    elif w[0] == "wait":
        t = threads[w[1]]
        if mutation == "wake-no-wait" or not t[ON_CPU]:
            for dst in allowed(t[MASK]):
                t2, r2, o2, w2 = fresh()
                w2[0], w2[4] = "insert", dst
                yield "wake-select", out(t2, r2, o2)
    elif w[0] == "insert":
        i, dst = w[1], w[4]
        if rqs[dst] is None:
            t = threads[i]
            t[ST], t[PLACE], t[CPU], t[PI] = "ready", "q", dst, None
            # A woken thread has not been switched out since: it still takes its lock when it runs.
            w[0], w[1], w[4] = "rest", None, None
            yield "wake-insert", out(threads, rqs, others)


def affinity_steps(s, mutation):
    threads, _, rqs, others = thaw(s)
    a = others[1]

    def out(t, r, o):
        return freeze((t, [list(x) for x in s[1]], r, o))

    def fresh():
        threads, _, rqs, others = thaw(s)
        return threads, rqs, others, others[1]

    def done(t, o):
        t[a[1]][PI] = None
        o[1][:] = ["rest", None, None, None, None]

    if a[0] == "rest":
        for i, t in enumerate(threads):
            if t[ST] != "free" and t[PI] is None:
                for mask in (1, 2, 3):
                    if mask != t[MASK]:
                        t2, r2, o2, a2 = fresh()
                        t2[i][PI] = AFFINITY
                        a2[0], a2[1], a2[2] = "look", i, mask
                        yield "affinity-lock-pi", out(t2, r2, o2)
    elif a[0] == "look":
        t = threads[a[1]]
        # The mask is an atomic, written under the PI lock alone, before any run queue lock.
        t[MASK] = a[2]
        if t[ST] in ("run", "ready"):
            a[0], a[3] = "lock_rq", t[CPU]
        else:
            done(threads, others)
        yield "affinity-look", out(threads, rqs, others)
    elif a[0] == "lock_rq":
        if rqs[a[3]] is None:
            rqs[a[3]] = AFFINITY
            a[0] = "check"
            yield "affinity-lock-rq", out(threads, rqs, others)
    elif a[0] == "check":
        t, src = threads[a[1]], a[3]
        if t[PLACE] == "moving" or t[CPU] != src:
            rqs[src] = None
            a[0], a[3] = "lock_rq", t[CPU]
        else:
            if t[PLACE] == "q" and not a[2] & (1 << src):
                a[0] = "move_wait"
            else:
                rqs[src] = None
                done(threads, others)
        yield "affinity-check", out(threads, rqs, others)
    elif a[0] == "move_wait":
        t = threads[a[1]]
        if mutation == "move-no-wait" or not t[ON_CPU]:
            t[PLACE] = "moving"
            rqs[a[3]] = None
            a[0] = "move_select"
            yield "affinity-detach", out(threads, rqs, others)
    elif a[0] == "move_select":
        for dst in allowed(threads[a[1]][MASK]):
            t2, r2, o2, a2 = fresh()
            a2[0], a2[4] = "move_insert", dst
            yield "affinity-select", out(t2, r2, o2)
    elif a[0] == "move_insert":
        i, dst = a[1], a[4]
        if rqs[dst] is None:
            threads[i][PLACE], threads[i][CPU] = "q", dst
            done(threads, others)
            yield "affinity-insert", out(threads, rqs, others)


def reaper_steps(s, mutation):
    threads, _, rqs, others = thaw(s)
    r = others[2]

    def out(t, o):
        return freeze((t, [list(x) for x in s[1]], [x for x in s[2]], o))

    if r[0] == "rest":
        for i, t in enumerate(threads):
            if t[ST] == "dead" and t[PI] is None:
                t2, _, _, o2 = thaw(s)
                o2[2][0], o2[2][1] = "wait", i
                yield "reap-choose", out(t2, o2)
    elif r[0] == "wait":
        i = r[1]
        if threads[i][PI] is None and (mutation == "reap-no-wait" or not threads[i][ON_CPU]):
            if any(cpu[STACK] == i for cpu in s[1]):
                raise Violation(f"reaper freed thread {i} with a CPU on its stack")
            # Reaped, then spawned again, so that the run does not come to an end.
            threads[i] = ["ready", "q", 0, False, None, 3, False]
            others[2][:] = ["rest", None, None, None, None]
            yield "reap", out(threads, others)


def successors(s, mutation):
    for cpu in CPUS:
        for label, n in cpu_steps(s, cpu, mutation):
            yield cpu, label, n
    for label, n in waker_steps(s, mutation):
        yield WAKER, label, n
    for label, n in affinity_steps(s, mutation):
        yield AFFINITY, label, n
    for label, n in reaper_steps(s, mutation):
        yield REAPER, label, n


def check_state(s):
    threads, cpus, _, others = s
    if others[1][0] == "rest":
        for i, t in enumerate(threads):
            if t[PLACE] == "q" and not t[MASK] & (1 << t[CPU]):
                raise Violation(f"thread {i} is queued on a CPU its affinity does not name")


def at_rest(s, actor):
    _, cpus, _, others = s
    if actor in CPUS:
        return cpus[actor][PC] == "run"
    return others[actor - 2][0] == "rest"


def trace(parents, s):
    steps = []
    while parents[s] is not None:
        s, actor, label = parents[s]
        steps.append(f"{NAMES[actor]}: {label}")
    return steps[::-1]


def explore(num_threads, mutation):
    start = initial(num_threads)
    ids = {start: 0}
    states = [start]
    parents = {start: None}
    back = [[]]
    queue = deque([start])
    while queue:
        s = queue.popleft()
        here = ids[s]
        try:
            check_state(s)
            for actor, label, n in successors(s, mutation):
                if n not in ids:
                    ids[n] = len(states)
                    states.append(n)
                    back.append([])
                    parents[n] = (s, actor, label)
                    queue.append(n)
                back[ids[n]].append(here)
        except Violation as v:
            return len(states), str(v), trace(parents, s)

    for actor in ACTORS:
        can = bytearray(len(states))
        todo = [i for i, s in enumerate(states) if at_rest(s, actor)]
        for i in todo:
            can[i] = 1
        while todo:
            for j in back[todo.pop()]:
                if not can[j]:
                    can[j] = 1
                    todo.append(j)
        for i, ok in enumerate(can):
            if not ok:
                return len(states), f"{NAMES[actor]} can never finish", trace(parents, states[i])
    return len(states), None, []


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--threads", type=int, default=2)
    parser.add_argument("--mutate", choices=MUTATIONS)
    args = parser.parse_args()

    count, problem, steps = explore(args.threads, args.mutate)
    if problem is None:
        print(f"ok: {count} states, {args.threads} threads, mutation {args.mutate}")
        return 0
    print(f"FAIL after {count} states: {problem}")
    for step in steps:
        print(f"  {step}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
