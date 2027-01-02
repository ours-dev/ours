#!/usr/bin/env python3
"""Tests of lockless runtime read stabilization (ours/monitor/runtime_consistency)."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.monitor import analysis, model, runtime, runtime_consistency  # noqa: E402

SLIDE = model.SLIDE
OFFSETS = (0x10000, -0x1800)

MINI_RUNTIME_NM = """\
0000000000003000 0000000000000020 b ours::mm::CpuLocal::CPU_OFFSETS
0000000000005000 0000000000000008 d ours::mm::CpuLocal::Current<ours::task::Thread*>::CURRENT_INSTANCE
0000000000005100 0000000000000190 d ours::mm::CpuLocal::Current<ours::task::Scheduler>::CURRENT_INSTANCE
0000000000006000 0000000000000010 b ours::mm::(anonymous namespace)::NODES
0000000000006100 0000000000000050 b ours::mm::PmZone::TABLE
"""

MINI_RUNTIME_DWARF = """\
vmours: file format elf64-x86-64

0x00000010: DW_TAG_typedef
              DW_AT_type\t(0x00000011 "ffl::Fixed<long, 16UL>")
              DW_AT_name\t("Weight")
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_types.hpp")

0x00000020: DW_TAG_typedef
              DW_AT_type\t(0x00000021 "ffl::Fixed<long, 30UL>")
              DW_AT_name\t("Utilization")
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_types.hpp")

0x00000030: DW_TAG_enumeration_type
              DW_AT_name\t("Discipline")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x00000031:   DW_TAG_enumerator
                DW_AT_name\t("Normal")
                DW_AT_const_value\t(0)
0x00000032:   DW_TAG_enumerator
                DW_AT_name\t("Deadline")
                DW_AT_const_value\t(1)

0x00000040: DW_TAG_enumeration_type
              DW_AT_name\t("State")
              DW_AT_byte_size\t(0x02)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000041:   DW_TAG_enumerator
                DW_AT_name\t("Running")
                DW_AT_const_value\t(1)
0x00000042:   DW_TAG_enumerator
                DW_AT_name\t("Ready")
                DW_AT_const_value\t(2)
0x00000043:   DW_TAG_enumerator
                DW_AT_name\t("Parked")
                DW_AT_const_value\t(32)

0x00000050: DW_TAG_enumeration_type
              DW_AT_name\t("Flags")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000051:   DW_TAG_enumerator
                DW_AT_name\t("Interruptible")
                DW_AT_const_value\t(1)
0x00000052:   DW_TAG_enumerator
                DW_AT_name\t("Detached")
                DW_AT_const_value\t(4)

0x00000060: DW_TAG_enumeration_type
              DW_AT_name\t("State")
              DW_AT_byte_size\t(0x01)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x00000061:   DW_TAG_enumerator
                DW_AT_name\t("OffQueue")
                DW_AT_const_value\t(0)
0x00000062:   DW_TAG_enumerator
                DW_AT_name\t("Queued")
                DW_AT_const_value\t(1)
0x00000063:   DW_TAG_enumerator
                DW_AT_name\t("Running")
                DW_AT_const_value\t(2)

0x00000070: DW_TAG_enumeration_type
              DW_AT_name\t("ZoneType")
              DW_AT_byte_size\t(0x04)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/types.hpp")
0x00000071:   DW_TAG_enumerator
                DW_AT_name\t("Dma")
                DW_AT_const_value\t(0)
0x00000072:   DW_TAG_enumerator
                DW_AT_name\t("Dma32")
                DW_AT_const_value\t(1)
0x00000073:   DW_TAG_enumerator
                DW_AT_name\t("Normal")
                DW_AT_const_value\t(2)

0x00000100: DW_TAG_class_type
              DW_AT_name\t("Scheduler")
              DW_AT_byte_size\t(0x0190)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler.hpp")
0x00000101:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x00000102:   DW_TAG_member
                DW_AT_name\t("m_rqlock")
                DW_AT_data_member_location\t(0x08)
0x00000103:   DW_TAG_member
                DW_AT_name\t("m_which_cpu")
                DW_AT_data_member_location\t(0x10)
0x00000104:   DW_TAG_member
                DW_AT_name\t("m_curr_thread")
                DW_AT_data_member_location\t(0x28)
0x00000105:   DW_TAG_member
                DW_AT_name\t("m_fair")
                DW_AT_data_member_location\t(0x30)
0x00000106:   DW_TAG_member
                DW_AT_name\t("m_deadline")
                DW_AT_data_member_location\t(0xc0)
0x00000107:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x0140)
0x00000108:   DW_TAG_member
                DW_AT_name\t("m_idle_thread")
                DW_AT_data_member_location\t(0x0158)

0x00000110: DW_TAG_class_type
              DW_AT_name\t("FairScheduler")
              DW_AT_byte_size\t(0x90)
              DW_AT_decl_file\t("./kernel/include/ours/task/fair.hpp")
0x00000111:   DW_TAG_member
                DW_AT_name\t("m_queue")
                DW_AT_data_member_location\t(0x08)
0x00000112:   DW_TAG_member
                DW_AT_name\t("m_load")
                DW_AT_data_member_location\t(0x70)
0x00000113:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x78)

0x00000120: DW_TAG_class_type
              DW_AT_name\t("FairRunQueue")
              DW_AT_byte_size\t(0x60)
              DW_AT_decl_file\t("./kernel/include/ours/task/fair.hpp")
0x00000121:   DW_TAG_member
                DW_AT_name\t("m_num_queued")
                DW_AT_data_member_location\t(0x58)

0x00000130: DW_TAG_class_type
              DW_AT_name\t("DeadlineScheduler")
              DW_AT_byte_size\t(0x70)
              DW_AT_decl_file\t("./kernel/include/ours/task/deadline.hpp")
0x00000131:   DW_TAG_member
                DW_AT_name\t("m_num_queued")
                DW_AT_data_member_location\t(0x48)
0x00000132:   DW_TAG_member
                DW_AT_name\t("m_utilization")
                DW_AT_data_member_location\t(0x50)
0x00000133:   DW_TAG_member
                DW_AT_name\t("m_num_runnable")
                DW_AT_data_member_location\t(0x58)

0x00000140: DW_TAG_class_type
              DW_AT_name\t("Thread")
              DW_AT_byte_size\t(0x0390)
              DW_AT_decl_file\t("./kernel/include/ours/task/thread.hpp")
0x00000141:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x00000142:   DW_TAG_member
                DW_AT_name\t("m_arch_thread")
                DW_AT_data_member_location\t(0x08)
0x00000143:   DW_TAG_member
                DW_AT_name\t("m_name")
                DW_AT_data_member_location\t(0x38)
0x00000144:   DW_TAG_member
                DW_AT_name\t("m_aspace")
                DW_AT_data_member_location\t(0x58)
0x00000144a:   DW_TAG_member
                DW_AT_name\t("m_user_callbacks")
                DW_AT_data_member_location\t(0x60)
0x00000145:   DW_TAG_member
                DW_AT_name\t("m_stack")
                DW_AT_data_member_location\t(0x70)
0x00000146:   DW_TAG_member
                DW_AT_name\t("m_tid")
                DW_AT_data_member_location\t(0x88)
0x00000147:   DW_TAG_member
                DW_AT_name\t("m_resource_lock")
                DW_AT_data_member_location\t(0x90)
0x00000148:   DW_TAG_member
                DW_AT_name\t("m_flags")
                DW_AT_data_member_location\t(0x98)
0x00000149:   DW_TAG_member
                DW_AT_name\t("m_state")
                DW_AT_data_member_location\t(0x9c)
0x00000149a:   DW_TAG_member
                DW_AT_name\t("m_is_idle")
                DW_AT_data_member_location\t(0xa4)
0x0000014a:   DW_TAG_member
                DW_AT_name\t("m_pi_lock")
                DW_AT_data_member_location\t(0xc0)
0x0000014b:   DW_TAG_member
                DW_AT_name\t("m_scheduler_state")
                DW_AT_data_member_location\t(0xd0)
0x0000014c:   DW_TAG_member
                DW_AT_name\t("m_waiter_state")
                DW_AT_data_member_location\t(0x02b0)

0x00000150: DW_TAG_class_type
              DW_AT_name\t("X86Thread")
              DW_AT_byte_size\t(0x30)
              DW_AT_decl_file\t("./kernel/arch/x86/kernel/include/ours/arch/thread.hpp")
0x00000151:   DW_TAG_member
                DW_AT_name\t("m_sp")
                DW_AT_data_member_location\t(0x10)

0x00000160: DW_TAG_class_type
              DW_AT_name\t("Stack")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/stack.hpp")
0x00000161:   DW_TAG_member
                DW_AT_name\t("m_base")
                DW_AT_data_member_location\t(0x08)
0x00000162:   DW_TAG_member
                DW_AT_name\t("m_size")
                DW_AT_data_member_location\t(0x10)

0x00000170: DW_TAG_class_type
              DW_AT_name\t("ChainLock")
              DW_AT_byte_size\t(0x10)
              DW_AT_decl_file\t("./kernel/include/ours/sync/chain_lock.hpp")
0x00000171:   DW_TAG_member
                DW_AT_name\t("m_holder")
                DW_AT_data_member_location\t(0x08)

0x00000180: DW_TAG_class_type
              DW_AT_name\t("SchedulerState")
              DW_AT_byte_size\t(0x0150)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x00000181:   DW_TAG_member
                DW_AT_name\t("m_profile")
                DW_AT_data_member_location\t(0x58)
0x00000182:   DW_TAG_member
                DW_AT_name\t("m_last_cpu")
                DW_AT_data_member_location\t(0xd0)
0x00000183:   DW_TAG_member
                DW_AT_name\t("m_placement")
                DW_AT_data_member_location\t(0xd8)
0x00000184:   DW_TAG_member
                DW_AT_name\t("m_wake_cpu")
                DW_AT_data_member_location\t(0xe0)

0x00000190: DW_TAG_structure_type
              DW_AT_name\t("Profile")
              DW_AT_byte_size\t(0x78)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x00000191:   DW_TAG_member
                DW_AT_name\t("effective")
                DW_AT_data_member_location\t(0x28)

0x000001a0: DW_TAG_structure_type
              DW_AT_name\t("EffectiveProfile")
              DW_AT_byte_size\t(0x38)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x000001a1:   DW_TAG_member
                DW_AT_name\t("weight")
                DW_AT_data_member_location\t(0x00)
0x000001a2:   DW_TAG_member
                DW_AT_name\t("deadline")
                DW_AT_data_member_location\t(0x10)
0x000001a3:   DW_TAG_member
                DW_AT_name\t("discipline")
                DW_AT_data_member_location\t(0x30)

0x000001b0: DW_TAG_structure_type
              DW_AT_name\t("DeadlineParams")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_profiles.hpp")
0x000001b1:   DW_TAG_member
                DW_AT_name\t("capacity")
                DW_AT_data_member_location\t(0x00)
0x000001b2:   DW_TAG_member
                DW_AT_name\t("deadline")
                DW_AT_data_member_location\t(0x08)
0x000001b3:   DW_TAG_member
                DW_AT_name\t("utilization")
                DW_AT_data_member_location\t(0x10)

0x000001c0: DW_TAG_structure_type
              DW_AT_name\t("Value")
              DW_AT_byte_size\t(0x08)
              DW_AT_decl_file\t("./kernel/include/ours/task/scheduler_state.hpp")
0x000001c1:   DW_TAG_member
                DW_AT_name\t("cpu")
                DW_AT_data_member_location\t(0x00)
0x000001c2:   DW_TAG_member
                DW_AT_name\t("state")
                DW_AT_data_member_location\t(0x04)

0x000001d0: DW_TAG_class_type
              DW_AT_name\t("WaiterState")
              DW_AT_byte_size\t(0x78)
              DW_AT_decl_file\t("./kernel/include/ours/task/wait_queue_base.hpp")
0x000001d1:   DW_TAG_member
                DW_AT_name\t("m_waitqueue")
                DW_AT_data_member_location\t(0x08)

0x000001e0: DW_TAG_class_type
              DW_AT_name\t("PmNode")
              DW_AT_byte_size\t(0x1e00)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/pm_node.hpp")
0x000001e1:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x000001e2:   DW_TAG_member
                DW_AT_name\t("m_id")
                DW_AT_data_member_location\t(0x04)
0x000001e3:   DW_TAG_member
                DW_AT_name\t("m_hard_affinity")
                DW_AT_data_member_location\t(0x10)
0x000001e3a:   DW_TAG_member
                DW_AT_name\t("m_work_cpus")
                DW_AT_data_member_location\t(0x20)
0x000001e4:   DW_TAG_member
                DW_AT_name\t("m_start_pfn")
                DW_AT_data_member_location\t(0x28)
0x000001e5:   DW_TAG_member
                DW_AT_name\t("m_spanned_frames")
                DW_AT_data_member_location\t(0x30)
0x000001e6:   DW_TAG_member
                DW_AT_name\t("m_short_zones")
                DW_AT_data_member_location\t(0x1dc0)

0x000001f0: DW_TAG_class_type
              DW_AT_name\t("PmZone")
              DW_AT_byte_size\t(0x01c8)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/pm_zone.hpp")
0x000001f1:   DW_TAG_member
                DW_AT_name\t("m_canary")
                DW_AT_data_member_location\t(0x00)
0x000001f2:   DW_TAG_member
                DW_AT_name\t("m_nid")
                DW_AT_data_member_location\t(0x10)
0x000001f3:   DW_TAG_member
                DW_AT_name\t("m_lock")
                DW_AT_data_member_location\t(0x18)
0x000001f4:   DW_TAG_member
                DW_AT_name\t("m_type")
                DW_AT_data_member_location\t(0x20)
0x000001f5:   DW_TAG_member
                DW_AT_name\t("m_start_pfn")
                DW_AT_data_member_location\t(0x28)
0x000001f6:   DW_TAG_member
                DW_AT_name\t("m_present_frames")
                DW_AT_data_member_location\t(0x30)
0x000001f7:   DW_TAG_member
                DW_AT_name\t("m_free_frames")
                DW_AT_data_member_location\t(0x38)
0x000001f8:   DW_TAG_member
                DW_AT_name\t("m_spanned_frames")
                DW_AT_data_member_location\t(0x40)
0x000001f9:   DW_TAG_member
                DW_AT_name\t("m_reserved_frames")
                DW_AT_data_member_location\t(0x48)
0x000001fa:   DW_TAG_member
                DW_AT_name\t("m_watermarks")
                DW_AT_data_member_location\t(0x50)

0x00000200: DW_TAG_structure_type
              DW_AT_name\t("Watermarks")
              DW_AT_byte_size\t(0x18)
              DW_AT_decl_file\t("./kernel/mm/include/ours/mm/priv/admission.hpp")
0x00000201:   DW_TAG_member
                DW_AT_name\t("min")
                DW_AT_data_member_location\t(0x00)
0x00000202:   DW_TAG_member
                DW_AT_name\t("low")
                DW_AT_data_member_location\t(0x08)
0x00000203:   DW_TAG_member
                DW_AT_name\t("high")
                DW_AT_data_member_location\t(0x10)
"""


def _make_cpu(
    *,
    cpu: int = 1,
    online: bool = True,
    sched_ok: bool = True,
    which_cpu: int | None = None,
    curr_mismatch: bool = False,
    notes: list[str] | None = None,
    thread: dict | None = None,
) -> dict:
    if online and which_cpu is None:
        which_cpu = cpu
    if online and thread is None:
        thread = {
            "addr": "0xffffffff80021000",
            "name": "worker",
            "tid": 7,
            "state": "Running",
            "idle": False,
            "alarms": [],
        }
    return {
        "cpu": cpu,
        "online": online,
        "sched_ok": sched_ok,
        "which_cpu": which_cpu,
        "fair_queued": 0,
        "deadline_queued": 0,
        "queued": 0,
        "fair_runnable": 1 if online else 0,
        "deadline_runnable": 0,
        "runnable": 1 if online else 0,
        "fair_load": 1.0 if online else 0.0,
        "deadline_util": 0.0,
        "rqlock": "free",
        "curr_mismatch": curr_mismatch,
        "notes": list(notes) if notes is not None else [],
        "thread": thread,
    }


def _make_zone(
    *,
    zone_type: str = "Normal",
    present: int = 4000,
    free: int = 3500,
    reserved: int = 100,
    spanned: int = 4096,
    used: int | None = None,
    w_min: int = 64,
    w_low: int = 128,
    w_high: int = 256,
    status: str = "ok",
) -> dict:
    if used is None:
        used = max(0, present - free - reserved)
    return {
        "type": zone_type,
        "addr": "0xffffffff80034000",
        "start_pfn": 16,
        "present_frames": present,
        "free_frames": free,
        "reserved_frames": reserved,
        "used_frames": used,
        "spanned_frames": spanned,
        "watermark_min": w_min,
        "watermark_low": w_low,
        "watermark_high": w_high,
        "lock": "free",
        "status": status,
    }


def _snapshot_with_cpus(cpus: list[dict]) -> dict:
    return {
        "cpus": len(cpus),
        "points": [],
        "busy": [],
        "counters": [],
        "runtime": {
            "available": True,
            "reason": None,
            "cpus": cpus,
            "nodes": [],
        },
    }


class StabilizeCpuReadTests(unittest.TestCase):
    def test_healthy_read_performs_single_read_with_zero_retries(self):
        reads = 0
        sleeps: list[float] = []
        healthy = _make_cpu(cpu=0)

        def read_cpu() -> dict:
            nonlocal reads
            reads += 1
            return healthy

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.002, sleep=sleeps.append,
        )
        self.assertEqual(reads, 1)
        self.assertEqual(sleeps, [])
        self.assertEqual(result["stabilized_retries"], 0)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(result["notes"], [])
        self.assertEqual(result["thread"]["alarms"], [])
        self.assertEqual(analysis.findings(_snapshot_with_cpus([result])), [])

    def test_offline_cpu_performs_single_read_with_zero_retries(self):
        reads = 0
        sleeps: list[float] = []
        offline = _make_cpu(cpu=0, online=False, sched_ok=False, which_cpu=None,
                            notes=["offline"], thread=None)

        def read_cpu() -> dict:
            nonlocal reads
            reads += 1
            return offline

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.002, sleep=sleeps.append,
        )
        self.assertEqual(reads, 1)
        self.assertEqual(sleeps, [])
        self.assertFalse(result["online"])
        self.assertEqual(result["stabilized_retries"], 0)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(result["notes"], ["offline"])

    def test_transient_curr_mismatch_clears_on_retry_2_without_alarms(self):
        sequence = [
            _make_cpu(cpu=1, curr_mismatch=True, notes=["sched says 0xdead0000"]),
            _make_cpu(cpu=1, curr_mismatch=True, notes=["sched says 0xdead0000"]),
            _make_cpu(cpu=1, curr_mismatch=False, notes=[]),
        ]
        idx = 0
        sleeps: list[float] = []

        def read_cpu() -> dict:
            nonlocal idx
            row = sequence[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.002, sleep=sleeps.append,
        )
        self.assertEqual(idx, 3)
        self.assertEqual(sleeps, [0.002, 0.002])
        self.assertFalse(result["curr_mismatch"])
        self.assertEqual(result["stabilized_retries"], 2)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(result["thread"]["alarms"], [])
        self.assertTrue(any("stabilized" in note and "2" in note for note in result["notes"]))
        self.assertEqual(analysis.findings(_snapshot_with_cpus([result])), [])

    def test_transient_parked_tear_clears_on_retry_2_without_raising_alarm(self):
        torn = _make_cpu(
            cpu=1,
            thread={
                "addr": "0xffffffff80021000",
                "name": "worker",
                "tid": 7,
                "state": "Parked",
                "waitqueue": None,
                "idle": False,
                "alarms": ["Parked 状态但没有等待队列"],
            },
        )
        settled = _make_cpu(
            cpu=1,
            thread={
                "addr": "0xffffffff80021000",
                "name": "worker",
                "tid": 7,
                "state": "Parked",
                "waitqueue": "0xffffffff80090000",
                "idle": False,
                "alarms": [],
            },
        )
        sequence = [torn, torn, settled]
        idx = 0
        sleeps: list[float] = []

        def read_cpu() -> dict:
            nonlocal idx
            row = sequence[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.002, sleep=sleeps.append,
        )
        self.assertEqual(idx, 3)
        self.assertEqual(sleeps, [0.002, 0.002])
        self.assertEqual(result["thread"]["alarms"], [])
        self.assertEqual(result["stabilized_retries"], 2)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(analysis.findings(_snapshot_with_cpus([result])), [])

    def test_transient_bad_canary_and_which_cpu_tear_clears_on_retry_2(self):
        bad_thread_canary = _make_cpu(
            cpu=0,
            thread={"addr": "0xffffffff80020000", "error": "canary 0xdeadbeef", "alarms": []},
        )
        bad_sched_canary = _make_cpu(
            cpu=0,
            sched_ok=False,
            notes=["scheduler canary 0x1234"],
        )
        healthy = _make_cpu(cpu=0)

        sequence = [bad_thread_canary, bad_sched_canary, healthy]
        idx = 0
        sleeps: list[float] = []

        def read_cpu() -> dict:
            nonlocal idx
            row = sequence[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.001, sleep=sleeps.append,
        )
        self.assertEqual(idx, 3)
        self.assertEqual(sleeps, [0.001, 0.001])
        self.assertTrue(result["sched_ok"])
        self.assertNotIn("error", result["thread"])
        self.assertEqual(result["stabilized_retries"], 2)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(analysis.findings(_snapshot_with_cpus([result])), [])

        # Also check transient unusual which_cpu clearing on retry #1.
        seq_which = [_make_cpu(cpu=1, which_cpu=9), _make_cpu(cpu=1, which_cpu=1)]
        idx_w = 0
        sleeps_w: list[float] = []

        def read_which() -> dict:
            nonlocal idx_w
            row = seq_which[idx_w]
            idx_w += 1
            return row

        res_w = runtime_consistency.stabilize_cpu_read(
            read_which, max_retries=3, retry_delay=0.001, sleep=sleeps_w.append,
        )
        self.assertEqual(idx_w, 2)
        self.assertEqual(res_w["which_cpu"], 1)
        self.assertEqual(res_w["stabilized_retries"], 1)
        self.assertFalse(res_w["confirmed_anomaly"])
        self.assertEqual(analysis.findings(_snapshot_with_cpus([res_w])), [])

    def test_persistent_real_alarm_survives_all_retries_and_raises_thread_alarm(self):
        reads = 0
        sleeps: list[float] = []

        def read_cpu() -> dict:
            nonlocal reads
            reads += 1
            return _make_cpu(
                cpu=1,
                thread={
                    "addr": "0xffffffff80021000",
                    "name": "broken",
                    "tid": 99,
                    "state": "Running",
                    "idle": False,
                    "alarms": ["Fair 有效权重为 0"],
                },
            )

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=3, retry_delay=0.002, sleep=sleeps.append,
        )
        self.assertEqual(reads, 4)
        self.assertEqual(sleeps, [0.002, 0.002, 0.002])
        self.assertEqual(result["thread"]["alarms"], ["Fair 有效权重为 0"])
        self.assertEqual(result["stabilized_retries"], 0)
        self.assertTrue(result["confirmed_anomaly"])
        self.assertTrue(any("confirmed" in note for note in result["notes"]))

        findings = analysis.findings(_snapshot_with_cpus([result]))
        self.assertEqual([f["id"] for f in findings], ["error.thread_alarm"])
        self.assertIn("Fair 有效权重为 0", findings[0]["detail"])

    def test_transient_alarm_drops_while_persistent_alarm_is_retained(self):
        sequence = [
            _make_cpu(
                cpu=0,
                thread={
                    "addr": "0xffffffff80020000",
                    "name": "worker",
                    "tid": 5,
                    "state": "Running",
                    "idle": False,
                    "alarms": ["Parked 状态但没有等待队列", "Fair 有效权重为 0"],
                },
            ),
            _make_cpu(
                cpu=0,
                thread={
                    "addr": "0xffffffff80020000",
                    "name": "worker",
                    "tid": 5,
                    "state": "Running",
                    "idle": False,
                    "alarms": ["Fair 有效权重为 0"],
                },
            ),
        ]
        idx = 0

        def read_cpu() -> dict:
            nonlocal idx
            row = sequence[min(idx, len(sequence) - 1)]
            idx += 1
            return row

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=2, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(idx, 3)
        self.assertEqual(result["thread"]["alarms"], ["Fair 有效权重为 0"])
        self.assertTrue(result["confirmed_anomaly"])
        self.assertEqual(result["stabilized_retries"], 0)

    def test_zero_retries_and_invalid_arguments(self):
        torn = _make_cpu(cpu=0, curr_mismatch=True, notes=["sched says 0x1000"])
        reads = 0

        def read_cpu() -> dict:
            nonlocal reads
            reads += 1
            return torn

        result = runtime_consistency.stabilize_cpu_read(
            read_cpu, max_retries=0, retry_delay=0.002, sleep=lambda _: self.fail("must not sleep"),
        )
        self.assertEqual(reads, 1)
        self.assertTrue(result["curr_mismatch"])
        self.assertEqual(result["stabilized_retries"], 0)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertEqual(torn["notes"], ["sched says 0x1000"])

        with self.assertRaises(ValueError):
            runtime_consistency.stabilize_cpu_read(read_cpu, max_retries=-1)
        with self.assertRaises(ValueError):
            runtime_consistency.stabilize_cpu_read(read_cpu, retry_delay=-0.01)

    def test_persistent_which_cpu_and_bad_canary_are_confirmed(self):
        # Persistent which_cpu mismatch must remain reported and trigger error.thread_alarm.
        which_reads = 0

        def read_which() -> dict:
            nonlocal which_reads
            which_reads += 1
            return _make_cpu(cpu=1, which_cpu=7, notes=["which_cpu=7"])

        res_which = runtime_consistency.stabilize_cpu_read(
            read_which, max_retries=3, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(which_reads, 4)
        self.assertEqual(res_which["which_cpu"], 7)
        self.assertEqual(res_which["stabilized_retries"], 0)
        self.assertTrue(res_which["confirmed_anomaly"])
        findings = analysis.findings(_snapshot_with_cpus([res_which]))
        self.assertEqual([f["id"] for f in findings], ["error.thread_alarm"])

        # Persistent bad thread canary preserves error and marks confirmed_anomaly.
        canary_reads = 0

        def read_canary() -> dict:
            nonlocal canary_reads
            canary_reads += 1
            return _make_cpu(
                cpu=0,
                thread={"addr": "0xffffffff80020000", "error": "canary 0xdeadbeef", "alarms": []},
            )

        res_canary = runtime_consistency.stabilize_cpu_read(
            read_canary, max_retries=2, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(canary_reads, 3)
        self.assertEqual(res_canary["thread"]["error"], "canary 0xdeadbeef")
        self.assertEqual(res_canary["stabilized_retries"], 0)
        self.assertTrue(res_canary["confirmed_anomaly"])


class SampleStableCpuIntegrationTests(unittest.TestCase):
    """End-to-end checks with real RuntimeReader and scripted live guest memory."""

    def setUp(self):
        self.layout = runtime.RuntimeLayout(
            runtime.parse_runtime_symbols(MINI_RUNTIME_NM),
            runtime.parse_dwarf(MINI_RUNTIME_DWARF),
        )
        self.reader = runtime.RuntimeReader(self.layout, cpus=2)
        self.t0_addr = SLIDE + 0x20000
        self.t1_addr = SLIDE + 0x21000

    def _build_cpu1_memory(
        self,
        *,
        sched_curr: int,
        thread_state: int,
        waitqueue: int,
        canary: int = runtime.MAGIC_THREAD,
    ) -> dict[int, bytes]:
        ptr_addr = (SLIDE + 0x5000 + OFFSETS[1]) & model.MASK
        sched_addr = (SLIDE + 0x5100 + OFFSETS[1]) & model.MASK

        sched = bytearray(0x190)
        struct.pack_into("<I", sched, 0x00, runtime.MAGIC_SCHEDULER)
        struct.pack_into("<I", sched, 0x10, 1)  # which_cpu = 1
        struct.pack_into("<Q", sched, 0x28, sched_curr)
        struct.pack_into("<Q", sched, 0x140, 1)  # num_runnable

        thread = bytearray(0x390)
        struct.pack_into("<I", thread, 0x00, canary)
        thread[0x38:0x38 + 5] = b"shell"
        struct.pack_into("<Q", thread, 0x70 + 0x08, 0xffff800000200000)
        struct.pack_into("<Q", thread, 0x70 + 0x10, 0x4000)
        struct.pack_into("<Q", thread, 0x08 + 0x10, 0xffff800000203000)
        struct.pack_into("<Q", thread, 0x88, 42)
        struct.pack_into("<B", thread, 0x9c, thread_state)
        eff = 0xd0 + 0x58 + 0x28
        struct.pack_into("<q", thread, eff + 0x00, 1 << 16)  # weight 1.0
        struct.pack_into("<I", thread, eff + 0x30, 0)  # Normal
        struct.pack_into("<I", thread, 0xd0 + 0xd0, 1)
        struct.pack_into("<I", thread, 0xd0 + 0xd8 + 0x00, 1)
        thread[0xd0 + 0xd8 + 0x04] = 2 if thread_state == 1 else 0
        struct.pack_into("<Q", thread, 0x02b0 + 0x08, waitqueue)

        return {
            ptr_addr: struct.pack("<Q", self.t1_addr),
            sched_addr: bytes(sched),
            self.t1_addr: bytes(thread),
        }

    def test_real_runtime_reader_stabilizes_transient_context_switch_and_park_tear(self):
        # Attempt 0: curr_mismatch + Parked without waitqueue.
        # Attempt 1: curr matches, still Parked without waitqueue (mid-park window).
        # Attempt 2: consistent Parked with waitqueue set.
        frames = [
            self._build_cpu1_memory(sched_curr=self.t0_addr, thread_state=32, waitqueue=0),
            self._build_cpu1_memory(sched_curr=self.t1_addr, thread_state=32, waitqueue=0),
            self._build_cpu1_memory(sched_curr=self.t1_addr, thread_state=32,
                                    waitqueue=0xffff800000900000),
        ]
        ptr_addr = (SLIDE + 0x5000 + OFFSETS[1]) & model.MASK
        attempt = -1

        def read(address: int, size: int) -> bytes:
            nonlocal attempt
            if address == ptr_addr:
                attempt += 1
            mem = frames[min(attempt, len(frames) - 1)]
            return mem[address][:size]

        sleeps: list[float] = []
        row = runtime_consistency.sample_stable_cpu(
            self.reader, read, cpu=1, offset=OFFSETS[1],
            max_retries=3, retry_delay=0.001, sleep=sleeps.append,
        )
        self.assertEqual(attempt, 2)
        self.assertEqual(sleeps, [0.001, 0.001])
        self.assertFalse(row["curr_mismatch"])
        self.assertEqual(row["thread"]["state"], "Parked")
        self.assertEqual(row["thread"]["waitqueue"], "0xffff800000900000")
        self.assertEqual(row["thread"]["alarms"], [])
        self.assertEqual(row["stabilized_retries"], 2)
        self.assertFalse(row["confirmed_anomaly"])
        self.assertEqual(analysis.findings(_snapshot_with_cpus([row])), [])

    def test_real_runtime_reader_reports_persistent_parked_bug_after_retries(self):
        broken_mem = self._build_cpu1_memory(
            sched_curr=self.t1_addr, thread_state=32, waitqueue=0,
        )
        ptr_addr = (SLIDE + 0x5000 + OFFSETS[1]) & model.MASK
        attempts = 0

        def read(address: int, size: int) -> bytes:
            nonlocal attempts
            if address == ptr_addr:
                attempts += 1
            return broken_mem[address][:size]

        row = runtime_consistency.sample_stable_cpu(
            self.reader, read, cpu=1, offset=OFFSETS[1],
            max_retries=3, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(attempts, 4)
        self.assertEqual(row["thread"]["alarms"], ["Parked 状态但没有等待队列"])
        self.assertEqual(row["stabilized_retries"], 0)
        self.assertTrue(row["confirmed_anomaly"])
        findings = analysis.findings(_snapshot_with_cpus([row]))
        self.assertEqual([f["id"] for f in findings], ["error.thread_alarm"])


class StabilizeZoneReadTests(unittest.TestCase):
    def test_healthy_zone_including_low_watermark_does_single_read(self):
        for status, free in (("ok", 3500), ("low", 100), ("min", 10)):
            with self.subTest(status=status):
                reads = 0
                sleeps: list[float] = []
                zone = _make_zone(present=4000, free=free, reserved=100, status=status)

                def read_zone() -> dict:
                    nonlocal reads
                    reads += 1
                    return zone

                result = runtime_consistency.stabilize_zone_read(
                    read_zone, max_retries=1, retry_delay=0.001, sleep=sleeps.append,
                )
                self.assertEqual(reads, 1)
                self.assertEqual(sleeps, [])
                self.assertIsNotNone(result)
                self.assertEqual(result["used_frames"], 4000 - free - 100)
                self.assertEqual(result["stabilized_retries"], 0)
                self.assertFalse(result["confirmed_anomaly"])
                self.assertEqual(result["notes"], [])

    def test_transient_zone_count_anomaly_stabilizes_on_retry(self):
        # Even when runtime.py clamped used_frames to 0, free + reserved > present
        # must be detected as inconsistent and retried.
        torn = _make_zone(present=4000, free=3900, reserved=300, used=0)
        clean = _make_zone(present=4000, free=3500, reserved=100, used=400)
        sequence = [torn, clean]
        idx = 0
        sleeps: list[float] = []

        def read_zone() -> dict:
            nonlocal idx
            row = sequence[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_zone_read(
            read_zone, max_retries=1, retry_delay=0.001, sleep=sleeps.append,
        )
        self.assertEqual(idx, 2)
        self.assertEqual(sleeps, [0.001])
        self.assertIsNotNone(result)
        self.assertEqual(result["free_frames"], 3500)
        self.assertEqual(result["reserved_frames"], 100)
        self.assertEqual(result["used_frames"], 400)
        self.assertEqual(result["stabilized_retries"], 1)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertTrue(any("stabilized" in note for note in result["notes"]))

    def test_transient_zone_bad_canary_recovers_on_retry(self):
        clean = _make_zone(present=4000, free=3500, reserved=100)
        sequence: list[dict | None] = [None, clean]
        idx = 0
        sleeps: list[float] = []

        def read_zone() -> dict | None:
            nonlocal idx
            row = sequence[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_zone_read(
            read_zone, max_retries=1, retry_delay=0.001, sleep=sleeps.append,
        )
        self.assertEqual(idx, 2)
        self.assertEqual(sleeps, [0.001])
        self.assertIsNotNone(result)
        self.assertEqual(result["stabilized_retries"], 1)
        self.assertFalse(result["confirmed_anomaly"])

    def test_persistent_zone_anomaly_clamps_used_frames_and_marks_confirmed(self):
        reads = 0

        def read_zone() -> dict:
            nonlocal reads
            reads += 1
            return _make_zone(present=100, free=90, reserved=30, used=-20)

        result = runtime_consistency.stabilize_zone_read(
            read_zone, max_retries=1, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(reads, 2)
        self.assertIsNotNone(result)
        self.assertEqual(result["used_frames"], 0)
        self.assertEqual(result["stabilized_retries"], 0)
        self.assertTrue(result["confirmed_anomaly"])
        self.assertTrue(any("confirmed" in note for note in result["notes"]))

        # Persistent bad canary (None) stays None after retry.
        none_reads = 0

        def read_missing() -> dict | None:
            nonlocal none_reads
            none_reads += 1
            return None

        self.assertIsNone(runtime_consistency.stabilize_zone_read(
            read_missing, max_retries=1, retry_delay=0.0, sleep=lambda _: None,
        ))
        self.assertEqual(none_reads, 2)

    def test_transient_watermark_inversion_stabilizes_on_retry(self):
        torn = _make_zone(w_min=512, w_low=128, w_high=256)
        clean = _make_zone(w_min=64, w_low=128, w_high=256)
        seq = [torn, clean]
        idx = 0

        def read_zone() -> dict:
            nonlocal idx
            row = seq[idx]
            idx += 1
            return row

        result = runtime_consistency.stabilize_zone_read(
            read_zone, max_retries=1, retry_delay=0.0, sleep=lambda _: None,
        )
        self.assertEqual(idx, 2)
        self.assertEqual(result["stabilized_retries"], 1)
        self.assertFalse(result["confirmed_anomaly"])
        self.assertTrue(runtime_consistency.is_zone_sane(result))

    def test_zone_suspect_reasons_cover_free_exceeds_present_and_spanned_bounds(self):
        over_free = _make_zone(present=100, free=150, reserved=0, used=0)
        self.assertIn("free_exceeds_present", runtime_consistency.zone_suspect_reasons(over_free))
        self.assertIn(
            "free_plus_reserved_exceeds_present",
            runtime_consistency.zone_suspect_reasons(over_free),
        )
        over_spanned = _make_zone(present=5000, free=1000, reserved=100, spanned=4096)
        self.assertIn(
            "present_exceeds_spanned",
            runtime_consistency.zone_suspect_reasons(over_spanned),
        )
        with self.assertRaises(ValueError):
            runtime_consistency.stabilize_zone_read(lambda: None, max_retries=-1)
        with self.assertRaises(ValueError):
            runtime_consistency.stabilize_zone_read(lambda: None, retry_delay=-0.5)


class HaltClockSeqlockTests(unittest.TestCase):
    def test_stable_even_sequence_succeeds_without_retries(self):
        raw = struct.pack("<I4xqq", 4, 123456, 789000)
        sample = runtime_consistency.read_halt_clock_stable(lambda: raw)
        self.assertTrue(sample.stable)
        self.assertEqual(sample.retries, 0)
        self.assertEqual(sample.sequence, 4)
        self.assertEqual(sample.halted_ns, 123456)
        self.assertEqual(sample.since_ns, 789000)
        self.assertTrue(sample.halted)

    def test_odd_or_changing_sequence_retries_until_consistent(self):
        frames = [
            # Attempt 0: writer inside end_halt() (sequence odd).
            struct.pack("<I4xqq", 5, 200000, 789000),
            # Attempt 1: seq=6 on first load, seq=8 on second load (crossed write).
            struct.pack("<I4xqq", 6, 200000, 0),
            struct.pack("<I4xqq", 8, 250000, 900000),
            # Attempt 2: seq=8 stable across both loads.
            struct.pack("<I4xqq", 8, 250000, 900000),
            struct.pack("<I4xqq", 8, 250000, 900000),
        ]
        idx = 0

        def read_raw() -> bytes:
            nonlocal idx
            buf = frames[idx]
            idx += 1
            return buf

        sample = runtime_consistency.read_halt_clock_stable(read_raw, max_retries=3)
        self.assertTrue(sample.stable)
        self.assertEqual(sample.retries, 2)
        self.assertEqual(sample.sequence, 8)
        self.assertEqual(sample.halted_ns, 250000)
        self.assertEqual(sample.since_ns, 900000)

    def test_always_odd_sequence_exhausts_retries_as_unstable(self):
        raw = struct.pack("<I4xqq", 7, 100, 200)
        sample = runtime_consistency.read_halt_clock_stable(lambda: raw, max_retries=2)
        self.assertFalse(sample.stable)
        self.assertEqual(sample.retries, 2)


if __name__ == "__main__":
    unittest.main()
