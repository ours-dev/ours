#!/usr/bin/env python3
"""Explores every interleaving of the Mutex of DESIGN.md with a few threads that take it for ever.

One step is one atomic access of the state word or one section under the queue's lock that no
lock-free access can change. Threads have equal weight, so a waiter that parks again goes back to
the front. A spin is a budget of looks, and may be given up at any of them.

It checks, in every reachable state:
  - one holder at most, and no thread left without a step to take;
  - free and Contended implies Woken; Woken and Handoff imply Contended;
  - one woken waiter at most, and Woken says whether there is one;
  - without Contended the queue is empty; a free mutex's queue has no owner; the owner of a held
    mutex's queue with waiters in it is the holder;
and then, for each thread, that no fair run keeps it from the mutex for ever: a cycle of states in
which it never gets in, although every thread that could step all along does.

    python3 .agents/tasks/mutex-convoy/model.py [--threads 3] [--spin 1] [--mutate NAME]
"""
import argparse
import sys
from collections import namedtuple

# pc: idle, spin, lock (waits for the queue's lock), park (holds it), cs, rel, rlock, rread, rcas,
# parked. role: N(ew) or W(oken). seen: what a release read, or the budget left to a spinner.
Thread = namedtuple("Thread", "pc role seen budget")
State = namedtuple("State", "owner c w h qowner queue lock threads")

MUTATIONS = ("no-claim", "no-queue-owner", "clear-woken-before-lock")


def with_thread(s, i, **changes):
    threads = list(s.threads)
    threads[i] = threads[i]._replace(**changes)
    return s._replace(threads=tuple(threads))


def steps(s, i, budget, mutation):
    """The states thread |i| can bring about in one step."""
    t = s.threads[i]
    bare = not (s.c or s.w or s.h)

    if t.pc == "idle":
        if s.owner is None and bare:
            yield with_thread(s._replace(owner=i), i, pc="cs", role="N")
        else:
            yield with_thread(s, i, pc="spin", role="N", budget=budget)

    elif t.pc == "spin":
        # Given up early: the holder is on this CPU.
        yield with_thread(s, i, pc="lock")
        if t.role == "N":
            if s.owner is None and bare:
                yield with_thread(s._replace(owner=i), i, pc="cs")
            elif s.owner is None and not s.h:
                yield with_thread(s, i, pc="lock")
            elif s.h or t.budget == 0:
                yield with_thread(s, i, pc="lock")
            else:
                yield with_thread(s, i, budget=t.budget - 1)
        else:
            if s.owner is None:
                yield with_thread(s, i, pc="lock")
            else:
                after = s if mutation == "no-claim" else s._replace(h=True)
                if t.budget == 0:
                    yield with_thread(after, i, pc="lock")
                else:
                    yield with_thread(after, i, budget=t.budget - 1)

    elif t.pc == "lock":
        if s.lock is None:
            yield with_thread(s._replace(lock=i), i, pc="park")

    elif t.pc == "park":
        takeable = s.owner is None and (t.role == "W" or not s.h)
        if takeable:
            if t.role == "N":
                c, w, h = s.c, s.w, s.h
            else:
                c, w, h = bool(s.queue), False, False
            qowner = None
            if s.queue and mutation != "no-queue-owner":
                qowner = i
            yield with_thread(s._replace(owner=i, c=c, w=w, h=h, qowner=qowner, lock=None),
                              i, pc="cs")
        elif s.owner is not None and not s.c:
            yield s._replace(c=True)
        else:
            if t.role == "N":
                queue, w, h = s.queue + (i,), s.w, s.h
            else:
                queue = (i,) + s.queue
                w = False
                h = mutation != "no-claim"
            yield with_thread(s._replace(queue=queue, w=w, h=h, c=True, qowner=s.owner, lock=None),
                              i, pc="parked")
        # Held, with spinning left: back to the spin. A woken waiter claims the next release before
        # it goes, or one that only ever finds the mutex held under this lock never claims it.
        if not takeable and s.owner is not None and t.budget > 0:
            after = s._replace(lock=None)
            if t.role == "W" and mutation != "no-claim":
                after = after._replace(c=True, h=True)
            if t.role == "W" or not s.h:
                yield with_thread(after, i, pc="spin", budget=t.budget - 1)
        if mutation == "clear-woken-before-lock" and t.role == "W" and not takeable:
            yield with_thread(s._replace(w=False, lock=None), i, pc="lock")

    elif t.pc == "cs":
        yield with_thread(s, i, pc="rel")

    elif t.pc == "rel":
        if s.owner == i and bare:
            yield with_thread(s._replace(owner=None), i, pc="idle")
        else:
            yield with_thread(s, i, pc="rlock")

    elif t.pc == "rlock":
        if s.lock is None:
            yield with_thread(s._replace(lock=i), i, pc="rread")

    elif t.pc == "rread":
        yield with_thread(s, i, pc="rcas", seen=(s.c, s.w, s.h))

    elif t.pc == "rcas":
        if (s.c, s.w, s.h) != t.seen:
            yield with_thread(s, i, pc="rread")
            return
        done = s._replace(lock=None, qowner=None)
        if s.w:
            yield with_thread(done._replace(owner=None, c=True), i, pc="idle", seen=None)
        elif not s.queue:
            yield with_thread(done._replace(owner=None, c=False, h=False), i, pc="idle", seen=None)
        else:
            head, rest = s.queue[0], s.queue[1:]
            if s.h:
                after = done._replace(owner=head, c=bool(rest), h=False, queue=rest,
                                      qowner=head if rest else None)
                after = with_thread(after, head, pc="cs")
            else:
                after = done._replace(owner=None, c=True, w=True, queue=rest)
                after = with_thread(after, head, pc="spin", role="W", budget=budget)
            yield with_thread(after, i, pc="idle", seen=None)


def broken(s):
    """The invariant |s| breaks, or None."""
    holders = [i for i, t in enumerate(s.threads) if t.pc in ("cs", "rel", "rlock", "rread", "rcas")]
    if len(holders) > 1:
        return "two holders"
    if holders and s.owner != holders[0]:
        return "the holder is not the owner"
    if not holders and s.owner is not None:
        return "an owner that does not hold"
    if s.owner is None and s.c and not s.w:
        return "free and Contended with nobody woken"
    if (s.w or s.h) and not s.c:
        return "Woken or Handoff without Contended"
    woken = [i for i, t in enumerate(s.threads)
             if t.role == "W" and t.pc in ("spin", "lock", "park")]
    if len(woken) > 1:
        return "two woken waiters"
    if s.w != bool(woken):
        return "Woken does not say whether a waiter is woken"
    if not s.c and s.queue:
        return "waiters without Contended"
    if s.lock is None:
        if s.owner is None and s.qowner is not None:
            return "a free mutex whose queue has an owner"
        if s.owner is not None and s.queue and s.qowner != s.owner:
            return "the queue of a held mutex is not the holder's"
    return None


def explore(n, budget, mutation):
    start = State(None, False, False, False, None, (), None,
                  tuple(Thread("idle", "N", None, 0) for _ in range(n)))
    ids = {start: 0}
    states = [start]
    edges = []
    at = 0
    while at < len(states):
        s = states[at]
        out = []
        for i in range(n):
            for nxt in set(steps(s, i, budget, mutation)):
                j = ids.get(nxt)
                if j is None:
                    j = ids[nxt] = len(states)
                    states.append(nxt)
                    why = broken(nxt)
                    if why is not None:
                        return states, edges, f"{why}: {nxt}"
                out.append((i, j))
        if not out:
            return states, edges, f"no thread can step: {s}"
        edges.append(out)
        at += 1
    return states, edges, None


def components(nodes, succ):
    """Tarjan's strongly connected components, without recursion."""
    index, low, on, stack, result = {}, {}, set(), [], []
    for root in nodes:
        if root in index:
            continue
        work = [(root, iter(succ(root)))]
        index[root] = low[root] = len(index)
        stack.append(root)
        on.add(root)
        while work:
            v, it = work[-1]
            for w in it:
                if w not in index:
                    index[w] = low[w] = len(index)
                    stack.append(w)
                    on.add(w)
                    work.append((w, iter(succ(w))))
                    break
                if w in on:
                    low[v] = min(low[v], index[w])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[v])
                if low[v] == index[v]:
                    component = []
                    while True:
                        w = stack.pop()
                        on.discard(w)
                        component.append(w)
                        if w == v:
                            break
                    result.append(component)
    return result


def starves(states, edges, n, victim):
    """A fair cycle in which |victim| never gets the mutex, as a set of states, or None.

    Fair means that a thread which can step again and again does. For a thread that waits for the
    queue's lock, that is the assumption that the lock does not pass it over for ever; a thread
    that only ever looks at a moment when the mutex is held is not excluded by it.
    """
    def got_in(j):
        return states[j].threads[victim].pc == "cs"

    enabled = [{i for i, _ in out} for out in edges]
    work = [{i for i in range(len(states)) if not got_in(i)}]
    while work:
        allowed = work.pop()

        def succ(v):
            return [w for _, w in edges[v] if w in allowed]

        for component in components(allowed, succ):
            inside = set(component)
            stepped = {i for v in component for i, w in edges[v] if w in inside}
            if not stepped:
                continue
            passed_over = {u for u in range(n)
                           if u not in stepped and any(u in enabled[v] for v in component)}
            if not passed_over:
                return component
            # No fair cycle goes through a state where one of them can step: look in the rest.
            rest = {v for v in component if not passed_over & enabled[v]}
            if rest:
                work.append(rest)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--threads", type=int, default=3)
    parser.add_argument("--spin", type=int, default=1)
    parser.add_argument("--mutate", choices=MUTATIONS)
    args = parser.parse_args()

    states, edges, error = explore(args.threads, args.spin, args.mutate)
    if error is not None:
        print(f"FAIL after {len(states)} states: {error}")
        return 1
    print(f"{args.threads} threads, spin {args.spin}: {len(states)} states, every invariant holds")
    for victim in range(args.threads):
        cycle = starves(states, edges, args.threads, victim)
        if cycle is not None:
            print(f"FAIL: thread {victim} can be kept out for ever, {len(cycle)} states, one of "
                  f"them {states[cycle[0]]}")
            return 1
    print("no thread can be kept out for ever")
    return 0


if __name__ == "__main__":
    sys.exit(main())
