"""Host-side consistency and bounded re-read stabilization for lockless QMP reads.

`ours monitor` inspects live guest memory via QMP `memsave` without halting vCPUs.
Because separate `memsave` calls happen at different instants and a single large
struct copy runs concurrently with guest writes, lockless reads can transiently
observe torn states:

- `CpuLocal::Current<Thread*>` vs `Scheduler::m_curr_thread` mid-context-switch
  (`Scheduler::switch_context` updates `m_curr_thread` before `Thread::Current::set`).
- `Thread::m_state == Parked` with `WaiterState::m_waitqueue == nullptr` between
  `set_state_parked()` and `waiter_state.m_waitqueue = this` (or on wake between
  clearing `m_waitqueue` and setting `State::Ready`).
- `EffectiveProfile::discipline` vs `deadline.utilization` / `weight` mid-recompute,
  `Placement` vs `on_cpu` during migration, or `X86Thread::m_sp` mid-switch.
- Stale `Thread*` or uninitialized `Scheduler`/`PmZone` canary during teardown or
  bring-up.
- `PmZone` frame counters transiently violating `free + reserved <= present` during
  concurrent `unwire()` + `adopt()`/`free_frames()`, or `Watermarks` mid-setup.

This module wraps single-shot reads with bounded retries ONLY when a read looks
suspect, adding zero overhead to healthy reads. Resolved transient tears are
recorded via `stabilized_retries` and a note instead of false-positive alarms,
while anomalies that persist across all retries remain intact and are flagged
with `confirmed_anomaly = True`.
"""
from __future__ import annotations

import struct
import time
from dataclasses import dataclass
from typing import Any, Callable

DEFAULT_CPU_MAX_RETRIES = 3
DEFAULT_CPU_RETRY_DELAY = 0.002
DEFAULT_ZONE_MAX_RETRIES = 1
DEFAULT_ZONE_RETRY_DELAY = 0.001
DEFAULT_HALT_CLOCK_MAX_RETRIES = 3

# Mirrors kernel/kernel/task/idle_power_thread.cpp HaltClock { u32 sequence; i64 halted_ns; i64 since_ns; }.
HALT_CLOCK_STRUCT = struct.Struct("<I4xqq")


def _validate_retry_params(max_retries: int, retry_delay: float) -> None:
    if max_retries < 0:
        raise ValueError(f"max_retries must be >= 0, got {max_retries}")
    if retry_delay < 0:
        raise ValueError(f"retry_delay must be >= 0, got {retry_delay}")


def _extend_unique(target: list[str], items: list[str]) -> None:
    for item in items:
        if item not in target:
            target.append(item)


def cpu_suspect_reasons(cpu_row: dict[str, Any]) -> list[str]:
    """Returns lockless-tear suspect reasons for a decoded CPU dict, or [] if healthy.

    Offline CPUs are never suspect. Online CPUs are suspect only on bad scheduler
    canary, unexpected `which_cpu`, `curr_mismatch`, bad thread canary/error, or
    non-empty thread `alarms`.
    """
    if not cpu_row.get("online"):
        return []

    reasons: list[str] = []
    sched_ok = bool(cpu_row.get("sched_ok"))
    if not sched_ok:
        reasons.append("sched_canary")

    which_cpu = cpu_row.get("which_cpu")
    if sched_ok and which_cpu is not None and which_cpu != cpu_row.get("cpu"):
        reasons.append("which_cpu")

    if cpu_row.get("curr_mismatch"):
        reasons.append("curr_mismatch")

    thread = cpu_row.get("thread")
    if isinstance(thread, dict):
        if thread.get("error"):
            reasons.append("thread_error")
        if thread.get("alarms"):
            reasons.append("thread_alarms")

    return reasons


def _annotate_cpu(
    cpu_row: dict[str, Any],
    *,
    stabilized_retries: int,
    confirmed_anomaly: bool,
    extra_note: str | None,
) -> dict[str, Any]:
    out = dict(cpu_row)
    notes = list(out.get("notes") or [])
    if extra_note is not None:
        notes.append(extra_note)
    out["notes"] = notes
    out["stabilized_retries"] = stabilized_retries
    out["confirmed_anomaly"] = confirmed_anomaly
    return out


def stabilize_cpu_read(
    read_cpu: Callable[[], dict[str, Any]],
    *,
    max_retries: int = DEFAULT_CPU_MAX_RETRIES,
    retry_delay: float = DEFAULT_CPU_RETRY_DELAY,
    sleep: Callable[[float], None] = time.sleep,
) -> dict[str, Any]:
    """Stabilizes a lockless per-CPU read with bounded retries on suspect tears.

    Healthy and offline CPUs execute `read_cpu()` exactly once with zero sleeps.
    Suspect reads retry up to `max_retries` times:
    - If a retry reads cleanly, returns the clean snapshot with
      `stabilized_retries = attempt`, `confirmed_anomaly = False`, and a note
      recording the resolved transient tear (no false-positive alarms).
    - If suspect conditions persist through all retries (for `max_retries >= 1`),
      returns the latest read with its alarms/errors intact,
      `stabilized_retries = 0`, `confirmed_anomaly = True`, and a confirmation note.
    """
    _validate_retry_params(max_retries, retry_delay)

    row = read_cpu()
    reasons = cpu_suspect_reasons(row)
    if not reasons or max_retries == 0:
        return _annotate_cpu(
            row, stabilized_retries=0, confirmed_anomaly=False, extra_note=None,
        )

    seen_reasons = list(reasons)
    for attempt in range(1, max_retries + 1):
        if retry_delay > 0:
            sleep(retry_delay)
        row = read_cpu()
        reasons = cpu_suspect_reasons(row)
        if not reasons:
            retry_word = "retry" if attempt == 1 else "retries"
            note = f"stabilized after {attempt} {retry_word} ({', '.join(seen_reasons)})"
            return _annotate_cpu(
                row, stabilized_retries=attempt, confirmed_anomaly=False, extra_note=note,
            )
        _extend_unique(seen_reasons, reasons)

    retry_word = "retry" if max_retries == 1 else "retries"
    note = f"confirmed persistent after {max_retries} {retry_word} ({', '.join(reasons)})"
    return _annotate_cpu(
        row, stabilized_retries=0, confirmed_anomaly=True, extra_note=note,
    )


def sample_stable_cpu(
    reader: Any,
    read: Callable[[int, int], bytes],
    cpu: int,
    offset: int,
    *,
    max_retries: int = DEFAULT_CPU_MAX_RETRIES,
    retry_delay: float = DEFAULT_CPU_RETRY_DELAY,
    sleep: Callable[[float], None] = time.sleep,
) -> dict[str, Any]:
    """Reads one CPU via `RuntimeReader._read_cpu` with a fresh thread cache per attempt.

    Passing a fresh empty `thread_cache` on every attempt ensures retries actually
    re-read guest `Thread` memory and prevents stale cross-CPU cached alarms.
    """
    return stabilize_cpu_read(
        lambda: reader._read_cpu(read, cpu, offset, {}),
        max_retries=max_retries,
        retry_delay=retry_delay,
        sleep=sleep,
    )


def zone_suspect_reasons(zone: dict[str, Any] | None) -> list[str]:
    """Returns sanity/tear suspect reasons for a decoded `PmZone` dict, or [] if sane.

    Validates canary presence, non-negative counts, `free <= present`,
    `free + reserved <= present` (so `used_frames` is non-negative without
    clamping), `present <= spanned` (when `spanned > 0`), and monotonic
    watermarks (`min <= low <= high`). Legitimate low/min memory pressure is NOT
    suspect.
    """
    if zone is None:
        return ["bad_canary"]

    reasons: list[str] = []
    if zone.get("canary_ok") is False or zone.get("error"):
        reasons.append("bad_canary")

    present = zone.get("present_frames", 0)
    free = zone.get("free_frames", 0)
    reserved = zone.get("reserved_frames", 0)
    spanned = zone.get("spanned_frames")
    used = zone.get("used_frames")

    if present < 0 or free < 0 or reserved < 0:
        reasons.append("negative_count")
    if free > present:
        reasons.append("free_exceeds_present")
    if free + reserved > present:
        reasons.append("free_plus_reserved_exceeds_present")
    if used is not None and used < 0:
        reasons.append("negative_used_frames")
    if spanned is not None and spanned > 0 and present > spanned:
        reasons.append("present_exceeds_spanned")

    if ("watermark_min" in zone and "watermark_low" in zone
            and "watermark_high" in zone):
        w_min = zone["watermark_min"]
        w_low = zone["watermark_low"]
        w_high = zone["watermark_high"]
        if w_min < 0 or w_low < 0 or w_high < 0 or not (w_min <= w_low <= w_high):
            reasons.append("watermark_order")

    return reasons


def is_zone_sane(zone: dict[str, Any] | None) -> bool:
    """Returns True when |zone| satisfies all `PmZone` structural invariants."""
    return not zone_suspect_reasons(zone)


def _annotate_zone(
    zone: dict[str, Any],
    *,
    stabilized_retries: int,
    confirmed_anomaly: bool,
    extra_note: str | None,
) -> dict[str, Any]:
    out = dict(zone)
    if ("present_frames" in out and "free_frames" in out
            and "reserved_frames" in out):
        out["used_frames"] = max(
            0, out["present_frames"] - out["free_frames"] - out["reserved_frames"],
        )
    elif "used_frames" in out and out["used_frames"] is not None:
        out["used_frames"] = max(0, out["used_frames"])

    notes = list(out.get("notes") or [])
    if extra_note is not None:
        notes.append(extra_note)
    out["notes"] = notes
    out["stabilized_retries"] = stabilized_retries
    out["confirmed_anomaly"] = confirmed_anomaly
    return out


def stabilize_zone_read(
    read_zone: Callable[[], dict[str, Any] | None],
    *,
    max_retries: int = DEFAULT_ZONE_MAX_RETRIES,
    retry_delay: float = DEFAULT_ZONE_RETRY_DELAY,
    sleep: Callable[[float], None] = time.sleep,
) -> dict[str, Any] | None:
    """Stabilizes a lockless `PmZone` read against count tears and transient bad canaries.

    `read_zone()` returns a decoded zone dict or `None` when the canary check fails.
    Healthy zones perform 1 read with 0 retries. Suspect reads retry up to
    `max_retries` times (default 1). Persistent `None` returns `None`; persistent
    count anomalies clamp `used_frames >= 0` and set `confirmed_anomaly = True`.
    """
    _validate_retry_params(max_retries, retry_delay)

    zone = read_zone()
    reasons = zone_suspect_reasons(zone)
    if not reasons or max_retries == 0:
        if zone is None:
            return None
        return _annotate_zone(
            zone, stabilized_retries=0, confirmed_anomaly=False, extra_note=None,
        )

    seen_reasons = list(reasons)
    for attempt in range(1, max_retries + 1):
        if retry_delay > 0:
            sleep(retry_delay)
        zone = read_zone()
        reasons = zone_suspect_reasons(zone)
        if not reasons and zone is not None:
            retry_word = "retry" if attempt == 1 else "retries"
            note = f"stabilized after {attempt} {retry_word} ({', '.join(seen_reasons)})"
            return _annotate_zone(
                zone, stabilized_retries=attempt, confirmed_anomaly=False, extra_note=note,
            )
        _extend_unique(seen_reasons, reasons)

    if zone is None:
        return None
    retry_word = "retry" if max_retries == 1 else "retries"
    note = f"confirmed persistent after {max_retries} {retry_word} ({', '.join(reasons)})"
    return _annotate_zone(
        zone, stabilized_retries=0, confirmed_anomaly=True, extra_note=note,
    )


@dataclass(frozen=True)
class HaltClockSample:
    """Seqlock-checked snapshot of `ours::task::(anonymous namespace)::HALT_CLOCK`."""
    sequence: int
    halted_ns: int
    since_ns: int
    stable: bool
    retries: int

    @property
    def halted(self) -> bool:
        return self.since_ns != 0


def read_halt_clock_stable(
    read_raw: Callable[[], bytes],
    *,
    max_retries: int = DEFAULT_HALT_CLOCK_MAX_RETRIES,
    retry_delay: float = 0.0,
    sleep: Callable[[float], None] = time.sleep,
) -> HaltClockSample:
    """Reads a multi-field `HaltClock` snapshot using its even/odd seqlock protocol.

    Note: `model.Reader.halted()` only checks the single 8-byte aligned atomic word
    `since_ns != 0`, so it already has no multi-field tear trap. Use this helper
    whenever `halted_ns` and `since_ns` must be read together without double-counting
    a halt transitioning inside `end_halt()`.
    """
    _validate_retry_params(max_retries, retry_delay)

    seq1, halted_ns, since_ns = 0, 0, 0
    for attempt in range(max_retries + 1):
        seq1, halted_ns, since_ns = HALT_CLOCK_STRUCT.unpack(read_raw())
        if (seq1 & 1) == 0:
            seq2, halted_ns2, since_ns2 = HALT_CLOCK_STRUCT.unpack(read_raw())
            if seq2 == seq1 and halted_ns2 == halted_ns and since_ns2 == since_ns:
                return HaltClockSample(
                    sequence=seq1,
                    halted_ns=halted_ns,
                    since_ns=since_ns,
                    stable=True,
                    retries=attempt,
                )
        if attempt < max_retries and retry_delay > 0:
            sleep(retry_delay)

    return HaltClockSample(
        sequence=seq1,
        halted_ns=halted_ns,
        since_ns=since_ns,
        stable=False,
        retries=max_retries,
    )
