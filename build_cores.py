#!/usr/bin/env python3
"""Run one step of a build without taking over the PC. The build scripts use it:

    python build_cores.py [--jobs N] -- cmake --build build --target shrekxl

It runs the command after "--" on half of the CPU's cores (or N of them), the last
ones, so not on the first core, the one the system uses most. Whatever the
command starts inherits both: the process affinity, and CMAKE_BUILD_PARALLEL_LEVEL,
which every `cmake --build` reads, the ones inside the configure step included.
"""

import argparse
import ctypes
import os
import subprocess
import sys
from pathlib import Path

WINDOWS = os.name == "nt"


def first_core(cpus):
    """The logical CPUs of the first core: CPU 0 and, with two threads a core, its other one."""
    try:
        if WINDOWS:
            class Info(ctypes.Structure):    # SYSTEM_LOGICAL_PROCESSOR_INFORMATION
                _fields_ = [("mask", ctypes.c_size_t), ("relation", ctypes.c_uint32),
                            ("rest", ctypes.c_uint64 * 2)]
            get = ctypes.WinDLL("kernel32", use_last_error=True).GetLogicalProcessorInformation
            size = ctypes.c_uint32(0)
            get(None, ctypes.byref(size))
            info = (Info * (size.value // ctypes.sizeof(Info)))()
            if get(info, ctypes.byref(size)):
                for i in info:
                    if i.relation == 0 and i.mask & 1:       # RelationProcessorCore
                        return {c for c in cpus if i.mask >> c & 1}
        else:
            text = Path("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list").read_text()
            found = set()
            for part in text.strip().split(","):
                a, _, b = part.partition("-")
                found.update(range(int(a), int(b or a) + 1))
            return found
    except (OSError, ValueError, AttributeError):
        pass
    return {0}


def use_cores(asked):
    """Leave the PC usable while this builds: returns how many jobs to run at once
    (half the logical CPUs unless --jobs says), and keeps this process on that many
    CPUs, the last ones, so never on the first core, which the system uses most.
    Every compiler started from here inherits that. The number of jobs alone is not
    enough: one Microsoft compiler runs several threads."""
    cpus = set(range(os.cpu_count() or 1))
    kernel32 = None
    try:
        if WINDOWS:
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.GetCurrentProcess.restype = ctypes.c_void_p
            kernel32.GetProcessAffinityMask.argtypes = [ctypes.c_void_p] + [ctypes.POINTER(ctypes.c_size_t)] * 2
            kernel32.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
            mine, system = ctypes.c_size_t(), ctypes.c_size_t()
            me = kernel32.GetCurrentProcess()
            # 0: a PC with more than 64 CPUs, in more than one group. Left alone.
            if kernel32.GetProcessAffinityMask(me, ctypes.byref(mine), ctypes.byref(system)) and mine.value:
                cpus = {c for c in range(64) if mine.value >> c & 1}
            else:
                kernel32 = None
        elif hasattr(os, "sched_getaffinity"):
            cpus = os.sched_getaffinity(0)
    except (OSError, AttributeError):
        kernel32 = None
    jobs = asked or max(1, len(cpus) // 2)
    rest = set(sorted(cpus - first_core(cpus))[-jobs:])
    kept_off = False
    if rest:
        try:
            if kernel32:
                kept_off = bool(kernel32.SetProcessAffinityMask(me, sum(1 << c for c in rest)))
            elif hasattr(os, "sched_setaffinity"):
                os.sched_setaffinity(0, rest)
                kept_off = True
        except OSError:
            pass
    print(f"Using {len(rest) if kept_off else min(jobs, len(cpus))} of {len(cpus)} logical CPU cores" + (", not core 0" if kept_off else "")
          + ("." if asked else " (--jobs N for another number)."), flush=True)
    return jobs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--jobs", type=int, metavar="N",
                    help="how many compilers to run at once (default: half the CPU's cores)")
    ap.add_argument("command", nargs="+", help="the command to run, after --")
    args = ap.parse_args()
    if args.jobs is not None and args.jobs < 1:
        ap.error("--jobs must be 1 or more")
    jobs = use_cores(args.jobs)
    return subprocess.run(args.command,
                          env=dict(os.environ, CMAKE_BUILD_PARALLEL_LEVEL=str(jobs))).returncode


if __name__ == "__main__":
    sys.exit(main())
