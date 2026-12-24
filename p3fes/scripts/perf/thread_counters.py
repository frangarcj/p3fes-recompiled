#!/usr/bin/env python3
"""Instructions, cycles and CPU time of each thread of a running process (macOS), from the kernel's own counters.
usage: thread_counters.py PID SECONDS > counters.json

Exact counts, not samples: they do not stop or slow the process, and instructions hardly change with the load of the Mac
(time and cycles do). GameThread is the guest's thread in the Mac build."""
import ctypes, json, struct, sys, time

lib = ctypes.CDLL('/usr/lib/libproc.dylib', use_errno=True)
LIST_THREAD_IDS, THREAD_INFO, THREAD_COUNTS = 28, 15, 34


def info(pid, flavor, arg, size):
    b = ctypes.create_string_buffer(size)
    n = lib.proc_pidinfo(pid, flavor, ctypes.c_uint64(arg), b, size)
    return b.raw[:max(n, 0)]


def snapshot(pid):
    out = {}
    for (tid,) in struct.iter_unpack('<Q', info(pid, LIST_THREAD_IDS, 0, 8 * 512)):
        c = info(pid, THREAD_COUNTS, tid, 8 + 40 * 4)
        if len(c) < 48:
            continue
        v = [0, 0, 0]
        for k in range(struct.unpack_from('<H', c)[0]):     # one entry per kind of core
            q = struct.unpack_from('<5Q', c, 8 + 40 * k)
            v = [v[0] + q[0], v[1] + q[1], v[2] + q[2] + q[3]]
        t = info(pid, THREAD_INFO, tid, 112)
        out[tid] = (t[48:112].split(b'\0')[0].decode(errors='replace') if len(t) == 112 else '', v)
    return out


if __name__ == '__main__':
    pid, seconds = int(sys.argv[1]), float(sys.argv[2])
    a, t0 = snapshot(pid), time.monotonic()
    time.sleep(seconds)
    b, t1 = snapshot(pid), time.monotonic()
    rows = [{'name': b[t][0], 'minstr_s': (b[t][1][0] - a[t][1][0]) / (t1 - t0) / 1e6,
             'mcycles_s': (b[t][1][1] - a[t][1][1]) / (t1 - t0) / 1e6} for t in b if t in a]
    rows.sort(key=lambda r: -r['minstr_s'])
    json.dump({'seconds': t1 - t0, 'threads': rows[:12]}, sys.stdout, indent=1)
