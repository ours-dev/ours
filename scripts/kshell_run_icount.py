#!/usr/bin/env python3
"""scripts/kshell_run.py with QEMU started under `-icount shift=0,sleep=off`.

Under icount the guest's clock is the number of guest instructions executed,
one nanosecond each at shift=0, not the host's time. A time the kernel measures
is then a count of instructions: the same on every run of the same image, and
free of the host's load, which is what a change of a few instructions needs to
be seen. It counts what every CPU of the machine executes, the idle ones
included, so it is the path's own count plus whatever else ran meanwhile; two
images compare, one count is not the path's (scripts/step_count.py gives that).

Takes kshell_run.py's own arguments, and is run from the root of the tree whose
scripts/kshell_run.py is wanted, as kshell_run.py is:

    SMP=2 python3 /path/to/kshell_run_icount.py --out out/pi 'switch.bench csv'

SMP=1 does not boot on this kernel (the APIC timer calibration never ends), so
give SMP=2 or more.
"""
from __future__ import annotations

import subprocess
import sys

sys.path.insert(0, "scripts")
import kshell_run  # noqa: E402  (the one of the tree this is run from)

_popen = subprocess.Popen


def popen(args, **kwargs):
    # kshell_run starts QEMU through scripts/qemu_boot.py, which passes what
    # follows its own arguments on to QEMU.
    if len(args) > 1 and str(args[1]).endswith("qemu_boot.py"):
        args = list(args) + ["-icount", "shift=0,sleep=off"]
    return _popen(args, **kwargs)


subprocess.Popen = popen

if __name__ == "__main__":
    sys.exit(kshell_run.main(sys.argv[1:]))
