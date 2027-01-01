"""Runs one program under the gap probe and samples what the kernel charges it.

Instructions, cycles, CPU time, footprint, wake-ups and energy come from
proc_pid_rusage (V6), context switches and system calls from proc_pidinfo:
the kernel's own ledgers, so a busy machine moves wall time, not these much.
"""
import ctypes as C
import json
import mmap
import os
import re
import selectors
import struct
import subprocess
import sys
import time
from pathlib import Path

lib = C.CDLL(None, use_errno=True)
lib.clock_gettime_nsec_np.restype = C.c_uint64
proc = C.CDLL('/usr/lib/libproc.dylib')


class Timebase(C.Structure):
    _fields_ = [('numer', C.c_uint32), ('denom', C.c_uint32)]


_tb = Timebase()
lib.mach_timebase_info(C.byref(_tb))
TICK = _tb.numer / _tb.denom

# index into the uint64 array that follows the 16-byte uuid of rusage_info_v6
FIELDS = dict(user=0, system=1, idle_wakeups=2, interrupt_wakeups=3, pageins=4, rss=6, footprint=7,
              disk_read=16, disk_written=17, peak=28, instructions=29, cycles=30, energy_nj=40)
TICKS = ('user', 'system')
PROBE = ['allocs', 'alloc_bytes', 'reads', 'read_bytes', 'opens', 'stats', 'enqueues', 'first_enqueue_ns',
         'last_enqueue_ns', 'audio_starts', 'audio_start_ns', 'audio_stops', 'audio_stop_ns', 'audio_renders',
         'decodes', 'sessions', 'session_ns', 'readers', 'reader_ns', 'assets', 'first_decode_ns', 'main_reads',
         'main_read_bytes', 'small_reads', 'main_stats', 'first_audio_start_ns', 'decodes_at_first_enqueue', 'links_started', 'links_refused']


def now():
    return lib.clock_gettime_nsec_np(4)  # CLOCK_MONOTONIC_RAW = libc++ steady_clock


def usage(pid):
    """The kernel's ledger for pid, or None when it has gone."""
    raw = (C.c_uint64 * 60)()
    if proc.proc_pid_rusage(pid, 6, C.byref(raw)) != 0:
        return None
    words = raw[2:]
    out = {name: words[i] for name, i in FIELDS.items()}
    for name in TICKS:
        out[name] = out[name] * TICK
    out['cpu_ms'] = (out.pop('user') + out.pop('system')) / 1e6
    task = (C.c_byte * 96)()
    if proc.proc_pidinfo(pid, 4, 0, C.byref(task), 96) == 96:  # PROC_PIDTASKINFO
        ints = struct.unpack_from('<12i', bytes(task), 48)
        out.update(faults=ints[1], mach_calls=ints[6], unix_calls=ints[7], switches=ints[8], threads=ints[9])
    return out


def delta(a, b):
    """b - a for counters, b for levels."""
    level = ('rss', 'footprint', 'peak', 'threads')
    return {k: b[k] if k in level else b[k] - a[k] for k in b if k in a}


def helpers(pid):
    """The VideoToolbox services launchd runs in pid's own domain."""
    text = subprocess.run(['/bin/launchctl', 'print', f'pid/{pid}'], capture_output=True, text=True).stdout
    return [int(m) for m in re.findall(r'^\s*(\d+)\s+\S+\s+com\.apple\.coremedia\.videodecoder', text, re.M) if int(m)]


class Run:
    """events: [(name, ns, record)]; samples: [(ns, usage)]; probe: final counters."""

    def first(self, name, after=0):
        return next((ns for n, ns, _ in self.events if n == name and ns >= after), None)

    def at(self, ns):
        """The ledger as last sampled at or before ns."""
        best = self.samples[0][1]
        for t, u in self.samples:
            if t > ns:
                break
            best = u
        return best


def run(cmd, env=None, dylib=None, allocs=False, period=0.002, timeout=60, scratch='.', on_event=None):
    env = dict(env or os.environ)
    r = Run()
    counters = None
    path = Path(scratch) / f'probe.{os.getpid()}'
    if dylib:
        path.write_bytes(bytes(8 * len(PROBE)))
        env.update(DYLD_INSERT_LIBRARIES=':'.join([str(dylib), *filter(None, [env.pop('GAP_PRELOAD', '')])]), GAP_PROBE=str(path))
        if allocs:
            env['GAP_PROBE_ALLOC'] = '1'
        handle = path.open('rb')
        counters = mmap.mmap(handle.fileno(), 8 * len(PROBE), prot=mmap.PROT_READ)
    read_probe = lambda: dict(zip(PROBE, struct.unpack(f'<{len(PROBE)}Q', counters[:]))) if counters else {}
    r.start = now()
    child = subprocess.Popen([str(c) for c in cmd], env=env, stdin=subprocess.DEVNULL,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    r.pid, r.events, r.samples, r.probes, r.lines = child.pid, [], [], [], []
    if on_event:
        on_event(r, 'start', {})
    buffered = b''
    deadline = time.monotonic() + timeout
    os.set_blocking(child.stdout.fileno(), False)
    with selectors.DefaultSelector() as poll:
        poll.register(child.stdout, selectors.EVENT_READ)
        done = False
        while not done:
            if time.monotonic() > deadline:
                child.kill()
                raise TimeoutError(' '.join(map(str, cmd)))
            u = usage(child.pid)
            if u:
                r.samples.append((now(), u))
                if counters:
                    r.probes.append((now(), read_probe()))
            if poll.select(period):
                chunk = child.stdout.read(1 << 20) or b''
                buffered += chunk
                *lines, buffered = buffered.split(b'\n')
                for line in lines:
                    r.lines.append(line.decode(errors='replace'))
                    if line.startswith(b'{'):
                        try:
                            record = json.loads(line)
                        except ValueError:
                            continue
                        name = record.get('event') or record.get('record')
                        ns = record.get('monotonic_ns') or now()
                        r.events.append((name, ns, record))
                        if on_event:
                            on_event(r, name, record)
                if not chunk:  # closed its output: wait without reaping, the ledger stays readable
                    lib.waitid(1, child.pid, (C.c_byte * 128)(), 0x4 | 0x20)  # P_PID, WEXITED | WNOWAIT
                    r.samples.append((now(), usage(child.pid) or u))
                    done = True
    r.end = now()
    r.code = child.wait()
    r.final = r.samples[-1][1] if r.samples else {}
    r.probe = read_probe()
    path.unlink(missing_ok=True)
    return r


def best(rows, key):
    """min and median of key over rows."""
    values = sorted(row[key] for row in rows if row.get(key) is not None)
    return (values[0], values[len(values) // 2]) if values else (None, None)
