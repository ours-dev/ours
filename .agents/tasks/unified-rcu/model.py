#!/usr/bin/env python3
"""Explicit-state BFS model checker for ours::sync::Rcu (Per-CPU Epoch-Counter RCU).

Models two core concurrency protocols exhaustively:

1. `reclaim`: Per-CPU Epoch-Counter reclamation with:
   - 1 Writer performing two consecutive publish -> retract -> synchronize -> free rounds
     (testing epoch reuse, stale-epoch reader CAS, and continuous reader non-starvation).
   - 1 Reader thread on CPU 1 (load epoch -> CAS state -> load ptr -> deref -> exit).
   - 1 Hard-IRQ handler on CPU 1 that can preempt the Reader thread at ANY step (including
     between loading epoch and CAS, and while inside a read section).
   - CPU 1 hotplug (offline <-> online when idle).
   - Explicit store-buffer modeling for the SB fence between writer retract/scan and reader
     CAS/ptr-load (so `--mutate no-fence` proves the SB fence is essential).

   Modeling assumptions:
   - Sequential consistency holds for seq_cst fences and acquire/release pairing except where
     explicitly relaxed by `--mutate no-fence`.
   - Preemption is disabled for the Reader thread on CPU 1 (so it stays on CPU 1).

2. `coordinator`: Multi-writer RcuCoordinator coalescing over a single WaitQueue with:
   - 3 concurrent Writers calling retract() -> rcu_synchronize().
   - Exact park_thread / notify_all_with lock-protected state transitions.
   - Verifies: single active driver, no premature return (every returning writer has a
     completed GP that started strictly after its retract), and deadlock/lost-wakeup freedom.
"""

from __future__ import annotations

import argparse
from collections import deque
import sys
import time
from typing import Dict, List, Optional, Set, Tuple


# ---------------------------------------------------------------------------
# Model 1: Per-CPU Epoch-Counter Reclamation + Hard IRQ + CPU Hotplug
# ---------------------------------------------------------------------------

def run_reclaim_model(mutation: Optional[str] = None) -> Tuple[bool, int, str]:
    """Exhaustive BFS for per-CPU epoch reclamation safety and liveness."""
    # State tuple:
    #   w_pc: 0=init_round, 1=retracted, 2=epoch_bumped, 3=fenced, 4=scanning, 5=freed, 6=done
    #   w_round: 0 or 1 (two consecutive objects obj=1 and obj=2)
    #   w_target: target epoch for current GP (0 when idle)
    #   w_need_scan: bool (whether CPU 1 was in online_mask snapshot)
    #   g_epoch: monotonic global epoch (starts at 1)
    #   ptr: currently published object id (0=none, 1=obj1, 2=obj2)
    #   ptr_stale_for_r: Optional[int] (buffered old ptr visible ONLY under no-fence mutation)
    #   alive: tuple of bools (alive[0]=False, alive[1], alive[2])
    #   cpu1_online: bool
    #   c_epoch: CPU 1's stamped epoch
    #   c_depth: CPU 1's nesting depth (0..2)
    #   r_pc: 0=idle, 1=loaded_e, 2=in_guard, 3=loaded_ptr
    #   r_e: epoch loaded by Reader thread
    #   r_obj: object id held by Reader thread (0=none)
    #   r_did_fence: bool (tracks if reader's CAS happened before writer's fence or not)
    #   irq_pc: 0=idle, 1=loaded_e, 2=in_guard, 3=loaded_ptr
    #   irq_e: epoch loaded by IRQ handler
    #   irq_obj: object id held by IRQ handler (0=none)

    init = (
        0,      # w_pc
        0,      # w_round
        0,      # w_target
        False,  # w_need_scan
        1,      # g_epoch
        1,      # ptr (obj 1 published)
        None,   # ptr_stale_for_r
        (False, True, False),  # alive
        True,   # cpu1_online
        0,      # c_epoch
        0,      # c_depth
        0,      # r_pc
        0,      # r_e
        0,      # r_obj
        0,      # irq_pc
        0,      # irq_e
        0,      # irq_obj
    )

    def check_safety(s) -> Optional[str]:
        (
            w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale,
            alive, cpu1_online, c_epoch, c_depth,
            r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj
        ) = s
        if r_obj != 0 and not alive[r_obj]:
            return f"UAF: Reader thread holds freed obj {r_obj} (alive={alive})"
        if irq_obj != 0 and not alive[irq_obj]:
            return f"UAF: Hard IRQ holds freed obj {irq_obj} (alive={alive})"
        if not cpu1_online and c_depth != 0:
            return f"Hotplug violation: CPU 1 offline with depth={c_depth}"
        if c_depth < 0 or c_depth > 2:
            return f"Depth corruption: c_depth={c_depth}"
        return None

    def successors(s) -> List[Tuple[str, tuple]]:
        (
            w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale,
            alive, cpu1_online, c_epoch, c_depth,
            r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj
        ) = s
        out: List[Tuple[str, tuple]] = []

        # --- Writer transitions ---
        if w_pc == 0:
            # retract current object (w_round + 1)
            old_ptr = ptr
            stale = old_ptr if mutation == "no-fence" else None
            out.append((
                f"W:retract(obj={old_ptr})",
                (1, w_round, 0, False, g_epoch, 0, stale, alive,
                 cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
            ))
        elif w_pc == 1:
            # advance global epoch: target = g_epoch; g_epoch += 1
            out.append((
                f"W:bump_epoch({g_epoch}->{g_epoch+1})",
                (2, w_round, g_epoch, False, g_epoch + 1, ptr, ptr_stale, alive,
                 cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
            ))
        elif w_pc == 2:
            # fence(seq_cst) + snapshot Cpu::online_mask()
            need = cpu1_online
            if mutation == "skip-online-check":
                need = False
            out.append((
                f"W:snap_online(need_cpu1={need})",
                (3, w_round, w_target, need, g_epoch, ptr, ptr_stale, alive,
                 cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
            ))
        elif w_pc == 3:
            # Scan CPU 1 if needed
            if not w_need_scan:
                passed = True
            else:
                if mutation == "skip-epoch-check":
                    # Off-by-one bug: >= instead of >
                    passed = (c_depth == 0) or (c_epoch >= w_target)
                else:
                    passed = (c_depth == 0) or (c_epoch > w_target)
            if passed:
                out.append((
                    f"W:scan_pass(depth={c_depth},c_epoch={c_epoch},target={w_target})",
                    (4, w_round, w_target, False, g_epoch, ptr, ptr_stale, alive,
                     cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
                ))
        elif w_pc == 4:
            # Free retracted object
            obj = w_round + 1
            new_alive = list(alive)
            new_alive[obj] = False
            if w_round == 0:
                # Publish obj 2 for second round
                new_alive[2] = True
                out.append((
                    f"W:free(obj={obj})+publish(obj=2)",
                    (0, 1, 0, False, g_epoch, 2, None, tuple(new_alive),
                     cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
                ))
            else:
                out.append((
                    f"W:free(obj={obj})+done",
                    (5, 1, 0, False, g_epoch, 0, None, tuple(new_alive),
                     cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, irq_pc, irq_e, irq_obj)
                ))

        # --- CPU 1 transitions (only if online) ---
        if cpu1_online:
            # Hard IRQ preempts Reader thread: while irq_pc != 0, Reader thread cannot step!
            if irq_pc == 0:
                # Reader thread can step
                if r_pc == 0:
                    # Only allow starting new read if writer isn't already completely done
                    # (keeps state space finite while still testing continuous readers during all GPs)
                    if w_pc < 5:
                        out.append((
                            f"R:load_epoch(e={g_epoch})",
                            (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                             cpu1_online, c_epoch, c_depth, 1, g_epoch, 0, irq_pc, irq_e, irq_obj)
                        ))
                    # Also allow CPU 1 to go offline while idle
                    if c_depth == 0 and w_pc < 5:
                        out.append((
                            "CPU1:go_offline",
                            (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                             False, c_epoch, c_depth, 0, 0, 0, 0, 0, 0)
                        ))
                elif r_pc == 1:
                    # CAS state: depth 0 -> (r_e, 1) + fence(seq_cst)
                    assert c_depth == 0
                    # Under clean model, seq_cst fence clears any stale store-buffer visibility
                    # (if writer already retracted, ptr is 0 and reader cannot see old ptr).
                    # Under `no-fence` mutation, reader's ptr load may reorder before CAS
                    # and still observe `ptr_stale`!
                    new_stale = ptr_stale if mutation == "no-fence" else None
                    out.append((
                        f"R:cas_enter(e={r_e},depth=0->1)",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, new_stale, alive,
                         cpu1_online, r_e, 1, 2, r_e, 0, irq_pc, irq_e, irq_obj)
                    ))
                elif r_pc == 2:
                    # Load ptr
                    out.append((
                        f"R:load_ptr(ptr={ptr})",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, None, alive,
                         cpu1_online, c_epoch, c_depth, 3, r_e, ptr, irq_pc, irq_e, irq_obj)
                    ))
                    if mutation == "no-fence" and ptr_stale is not None:
                        # Reordered load sees pre-retract ptr!
                        out.append((
                            f"R:load_ptr_reordered(stale={ptr_stale})",
                            (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, None, alive,
                             cpu1_online, c_epoch, c_depth, 3, r_e, ptr_stale, irq_pc, irq_e, irq_obj)
                        ))
                elif r_pc == 3:
                    # Dereference (checked in safety) and exit guard: fetch_sub(1, release)
                    out.append((
                        f"R:exit(obj={r_obj},depth={c_depth}->{c_depth-1})",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                         cpu1_online, c_epoch, c_depth - 1, 0, 0, 0, irq_pc, irq_e, irq_obj)
                    ))

                # Hard IRQ may fire at ANY Reader pc while Writer not completely done
                if w_pc < 5:
                    out.append((
                        f"IRQ:enter+load_epoch(e={g_epoch})",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                         cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, 1, g_epoch, 0)
                    ))
            else:
                # Hard IRQ is active on CPU 1
                if irq_pc == 1:
                    if c_depth == 0:
                        out.append((
                            f"IRQ:cas_enter(e={irq_e},depth=0->1)",
                            (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                             cpu1_online, irq_e, 1, r_pc, r_e, r_obj, 2, irq_e, 0)
                        ))
                    else:
                        if mutation == "irq-overwrite-depth":
                            # Buggy non-atomic overwrite clobbers outer depth
                            new_d = 1
                        else:
                            new_d = c_depth + 1
                        out.append((
                            f"IRQ:cas_nest(depth={c_depth}->{new_d})",
                            (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                             cpu1_online, c_epoch, new_d, r_pc, r_e, r_obj, 2, irq_e, 0)
                        ))
                elif irq_pc == 2:
                    out.append((
                        f"IRQ:load_ptr(ptr={ptr})",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                         cpu1_online, c_epoch, c_depth, r_pc, r_e, r_obj, 3, irq_e, ptr)
                    ))
                elif irq_pc == 3:
                    new_d = 0 if mutation == "irq-overwrite-depth" else c_depth - 1
                    # Also if Reader was at r_pc==1 (between load_epoch and CAS), IRQ changed
                    # c_epoch so Reader's CAS would fail and reload fresh g_epoch on retry.
                    # Wait: our Reader r_pc==1 uses r_e directly without retrying — which is
                    # EVEN STRICTER (tests stale r_e surviving an IRQ!), proving safety holds
                    # even without CAS failure retry!
                    out.append((
                        f"IRQ:exit(obj={irq_obj},depth={c_depth}->{new_d})",
                        (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, ptr_stale, alive,
                         cpu1_online, c_epoch, new_d, r_pc, r_e, r_obj, 0, 0, 0)
                    ))
        else:
            # CPU 1 is offline: may come back online (seq_cst clears stale buffer)
            if w_pc < 5:
                out.append((
                    "CPU1:come_online",
                    (w_pc, w_round, w_target, w_need_scan, g_epoch, ptr, None, alive,
                     True, c_epoch, c_depth, 0, 0, 0, 0, 0, 0)
                ))

        return out

    return bfs_check("reclaim", init, check_safety, successors,
                     is_goal=lambda s: s[0] == 5 and s[11] == 0 and s[14] == 0)


# ---------------------------------------------------------------------------
# Model 2: Multi-Writer RcuCoordinator Coalescing over WaitQueue
# ---------------------------------------------------------------------------

def run_coordinator_model(mutation: Optional[str] = None) -> Tuple[bool, int, str]:
    """Exhaustive BFS for 3 concurrent writers coalescing via RcuCoordinator."""
    # Each writer i in {0, 1, 2}:
    #   pc:
    #     0 = not yet retracted
    #     1 = retracted, ready to call rcu_synchronize()
    #     2 = (only under check-outside-lock mutation) observed gp_running=True outside lock, about to park
    #     3 = parked on m_wq
    #     4 = elected driver, running drive_grace_period(my_gp)
    #     5 = done (returned from rcu_synchronize())
    #   target: target GP number (0 = unset)
    #   my_gp: GP number this writer is driving (0 = not driving)
    #   ret_mask_bit: whether retracted[i] is True
    #
    # Global state:
    #   started_gp: int
    #   completed_gp: int
    #   gp_running: bool
    #   gp_retract_snap: tuple of bitmasks indexed by gp (gp=1..3); bit i set iff writer i
    #                    had retracted BEFORE GP `gp` started!
    #   writers: tuple of 3 (pc, target, my_gp)
    #   retracted_mask: int (3-bit mask)

    init = (
        0,          # started_gp
        0,          # completed_gp
        False,      # gp_running
        (0,),       # gp_retract_snap (index 0 unused)
        ((0, 0, 0), (0, 0, 0), (0, 0, 0), (0, 0, 0)),
        0,          # retracted_mask
    )

    def check_safety(s) -> Optional[str]:
        started_gp, completed_gp, gp_running, snaps, writers, ret_mask = s
        drivers = [i for i, (pc, _, _) in enumerate(writers) if pc == 4]
        if len(drivers) > 1:
            return f"Multiple simultaneous GP drivers: {drivers}"
        if (len(drivers) == 1) != gp_running:
            return f"gp_running={gp_running} inconsistent with drivers={drivers}"
        for i, (pc, target, my_gp) in enumerate(writers):
            if pc == 5:
                # Must exist a completed GP g (1..completed_gp) that started AFTER writer i retracted!
                covered = any((snaps[g] & (1 << i)) != 0 for g in range(1, completed_gp + 1))
                if not covered:
                    return (f"PREMATURE RETURN (UAF): writer {i} returned at completed_gp={completed_gp}, "
                            f"target={target}, snaps={snaps}")
        return None

    def successors(s) -> List[Tuple[str, tuple]]:
        started_gp, completed_gp, gp_running, snaps, writers, ret_mask = s
        out: List[Tuple[str, tuple]] = []

        for i in range(4):
            pc, target, my_gp = writers[i]
            if pc == 0:
                # Retract
                nw = list(writers)
                nw[i] = (1, 0, 0)
                out.append((
                    f"W{i}:retract",
                    (started_gp, completed_gp, gp_running, snaps, tuple(nw), ret_mask | (1 << i))
                ))
            elif pc == 1:
                # Inside m_wq.park_thread(park_check) under m_wq lock
                t = target
                if t == 0:
                    if mutation == "target-completed-plus-1":
                        t = completed_gp + 1
                    else:
                        t = started_gp + 1

                if completed_gp >= t:
                    nw = list(writers)
                    nw[i] = (5, t, 0)
                    out.append((
                        f"W{i}:done_fast(target={t},comp={completed_gp})",
                        (started_gp, completed_gp, gp_running, snaps, tuple(nw), ret_mask)
                    ))
                elif not gp_running:
                    new_gp = started_gp + 1
                    new_snaps = snaps + (ret_mask,)
                    nw = list(writers)
                    nw[i] = (4, t, new_gp)
                    out.append((
                        f"W{i}:elect_driver(target={t},gp={new_gp})",
                        (new_gp, completed_gp, True, new_snaps, tuple(nw), ret_mask)
                    ))
                else:
                    if mutation == "check-outside-lock":
                        # Buggy: drop lock before parking
                        nw = list(writers)
                        nw[i] = (2, t, 0)
                        out.append((
                            f"W{i}:saw_running_unlocked(target={t})",
                            (started_gp, completed_gp, gp_running, snaps, tuple(nw), ret_mask)
                        ))
                    else:
                        nw = list(writers)
                        nw[i] = (3, t, 0)
                        out.append((
                            f"W{i}:park(target={t})",
                            (started_gp, completed_gp, gp_running, snaps, tuple(nw), ret_mask)
                        ))
            elif pc == 2:
                # Only under check-outside-lock mutation: park without re-checking under lock
                nw = list(writers)
                nw[i] = (3, target, 0)
                out.append((
                    f"W{i}:park_stale(target={target})",
                    (started_gp, completed_gp, gp_running, snaps, tuple(nw), ret_mask)
                ))
            elif pc == 4:
                # Driver finishes GP my_gp -> notify_all_with (or notify_one under mutation)
                nw = list(writers)
                new_comp = my_gp
                if new_comp >= target:
                    nw[i] = (5, target, 0)
                else:
                    nw[i] = (1, target, 0)

                parked = [j for j in range(4) if j != i and nw[j][0] == 3]
                if mutation == "wake-one-only":
                    # Buggy: wakes at most one waiter
                    if parked:
                        j = parked[0]
                        nw[j] = (1, nw[j][1], 0)
                else:
                    for j in parked:
                        nw[j] = (1, nw[j][1], 0)

                out.append((
                    f"W{i}:finish_gp(gp={my_gp},woke={len(parked)})",
                    (started_gp, new_comp, False, snaps, tuple(nw), ret_mask)
                ))

        return out

    return bfs_check("coordinator", init, check_safety, successors,
                     is_goal=lambda s: all(w[0] == 5 for w in s[4]))


# ---------------------------------------------------------------------------
# Generic BFS Safety + Reverse-BFS Progress/Deadlock Checker
# ---------------------------------------------------------------------------

def bfs_check(
    name: str,
    init: tuple,
    check_safety,
    successors,
    is_goal,
) -> Tuple[bool, int, str]:
    visited: Set[tuple] = {init}
    parent: Dict[tuple, Tuple[Optional[tuple], str]] = {init: (None, "INIT")}
    rev_edges: Dict[tuple, List[tuple]] = {init: []}
    q: deque = deque([init])
    goals: List[tuple] = []

    err = check_safety(init)
    if err:
        return False, 1, f"[{name}] Initial state violates safety: {err}"

    while q:
        s = q.popleft()
        if is_goal(s):
            goals.append(s)
        for label, nxt in successors(s):
            if nxt not in visited:
                visited.add(nxt)
                parent[nxt] = (s, label)
                rev_edges[nxt] = [s]
                err = check_safety(nxt)
                if err:
                    trace = reconstruct_trace(parent, nxt)
                    return False, len(visited), f"[{name}] SAFETY VIOLATION: {err}\n{trace}"
                q.append(nxt)
            else:
                rev_edges[nxt].append(s)

    # Progress / deadlock check: reverse BFS from all goal states
    can_reach_goal: Set[tuple] = set(goals)
    rq: deque = deque(goals)
    while rq:
        u = rq.popleft()
        for prev in rev_edges.get(u, []):
            if prev not in can_reach_goal:
                can_reach_goal.add(prev)
                rq.append(prev)

    stranded = visited - can_reach_goal
    if stranded:
        # Pick shortest trace to a stranded state
        sample = next(iter(stranded))
        trace = reconstruct_trace(parent, sample)
        return (
            False,
            len(visited),
            f"[{name}] LIVENESS/DEADLOCK VIOLATION: {len(stranded)} reachable states cannot reach goal!\n{trace}",
        )

    return True, len(visited), f"[{name}] PASS ({len(visited)} states, {len(goals)} goal states)"


def reconstruct_trace(parent: Dict[tuple, Tuple[Optional[tuple], str]], end: tuple) -> str:
    steps = []
    cur: Optional[tuple] = end
    while cur is not None:
        prev, label = parent[cur]
        steps.append(f"  {label} -> {cur}")
        cur = prev
    steps.reverse()
    return "\n".join(steps)


def main() -> int:
    parser = argparse.ArgumentParser(description="Formal BFS model checker for ours::sync::Rcu")
    parser.add_argument("--mutate", default=None, help="Run a single named mutation")
    parser.add_argument("--all-mutations", action="store_true",
                        help="Verify clean models PASS and all mutations FAIL")
    args = parser.parse_args()

    t0 = time.monotonic()

    reclaim_mutations = [
        "skip-epoch-check",
        "no-fence",
        "irq-overwrite-depth",
        "skip-online-check",
    ]
    coord_mutations = [
        "target-completed-plus-1",
        "wake-one-only",
        "check-outside-lock",
    ]

    if args.mutate:
        if args.mutate in reclaim_mutations:
            ok, n, msg = run_reclaim_model(args.mutate)
        elif args.mutate in coord_mutations:
            ok, n, msg = run_coordinator_model(args.mutate)
        else:
            print(f"Unknown mutation: {args.mutate}", file=sys.stderr)
            return 2
        print(msg)
        return 0 if ok else 1

    # Always run clean models first
    for fn in (run_reclaim_model, run_coordinator_model):
        ok, n, msg = fn(None)
        print(msg)
        if not ok:
            return 1

    if args.all_mutations:
        print("\n--- Mutation tests (each MUST fail) ---")
        for m in reclaim_mutations:
            ok, n, msg = run_reclaim_model(m)
            first_line = msg.splitlines()[0]
            if ok:
                print(f"ERROR: mutation '{m}' unexpectedly PASSED ({n} states)!")
                return 1
            print(f"  [CAUGHT] {m}: {first_line} ({n} states)")
        for m in coord_mutations:
            ok, n, msg = run_coordinator_model(m)
            first_line = msg.splitlines()[0]
            if ok:
                print(f"ERROR: mutation '{m}' unexpectedly PASSED ({n} states)!")
                return 1
            print(f"  [CAUGHT] {m}: {first_line} ({n} states)")

    elapsed = time.monotonic() - t0
    print(f"\nAll checks succeeded in {elapsed:.2f}s.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
