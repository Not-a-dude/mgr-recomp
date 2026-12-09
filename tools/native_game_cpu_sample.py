#!/usr/bin/env python3
"""Bounded read-only CPU_CLOCK IP sampler for exactly one private MGR process.

Uses Linux perf_event_open, mmap rings and acquire/release libatomic operations.
Does not ptrace, signal, change affinity/settings, launch a game or install tools.
--synthetic permits only a direct child; --self-test parses invented ring bytes.
"""
import argparse
import bisect
import collections
import ctypes
import fcntl
import json
import mmap
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import time

BASE = "$HOME/mgr-aot"
PREFIX = BASE + "/compatdata/pfx"
HEAD, TAIL, DATA_OFFSET, DATA_SIZE = 1024, 1032, 1040, 1048
SAMPLE, LOST, LOST_SAMPLES = 9, 2, 13
HEADER = struct.Struct("=IHH")


class PerfAttr(ctypes.Structure):
    _fields_ = [("type", ctypes.c_uint32), ("size", ctypes.c_uint32),
                ("config", ctypes.c_uint64), ("sample_freq", ctypes.c_uint64),
                ("sample_type", ctypes.c_uint64), ("read_format", ctypes.c_uint64),
                ("flags", ctypes.c_uint64), ("wakeup_events", ctypes.c_uint32),
                ("bp_type", ctypes.c_uint32), ("config1", ctypes.c_uint64)]


class Atomic:
    def __init__(self):
        try:
            self.library = ctypes.CDLL("libatomic.so.1")
            self.load = getattr(self.library, "__atomic_load_8")
            self.store = getattr(self.library, "__atomic_store_8")
        except (OSError, AttributeError) as error:
            raise RuntimeError("Acquire/release ring access unavailable (existing libatomic required): " + str(error))
        self.load.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.load.restype = ctypes.c_uint64
        self.store.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_int]
        self.store.restype = None

    def acquire(self, address):
        return self.load(address, 2)  # __ATOMIC_ACQUIRE

    def release(self, address, value):
        self.store(address, value, 3)  # __ATOMIC_RELEASE


def process_stat(pid):
    text = Path(f"/proc/{pid}/stat").read_text()
    fields = text[text.rfind(")") + 2:].split()
    return {"start_ticks": int(fields[19]), "parent_pid": int(fields[1])}


def comm(pid, tid=None):
    path = f"/proc/{pid}/comm" if tid is None else f"/proc/{pid}/task/{tid}/comm"
    return Path(path).read_text().strip()


def private_prefix(pid):
    entries = Path(f"/proc/{pid}/environ").read_bytes().split(b"\0")
    values = [entry.split(b"=", 1)[1] for entry in entries if entry.startswith(b"WINEPREFIX=")]
    if len(values) != 1:
        raise RuntimeError("Game needs exactly one WINEPREFIX environment entry")
    value = os.fsdecode(values[0])
    base, expected = os.path.realpath(BASE), os.path.realpath(PREFIX)
    if not os.path.isabs(value) or os.path.commonpath([base, expected]) != base:
        raise RuntimeError("Private prefix is not inside the explicit permitted base")
    if os.path.realpath(value) != expected:
        raise RuntimeError("MGR WINEPREFIX differs from the authorized private prefix")
    return value


def discover_game():
    found, unreadable = [], []
    for path in Path("/proc").iterdir():
        if not path.name.isdigit():
            continue
        try:
            name = comm(int(path.name))
        except (FileNotFoundError, ProcessLookupError):
            continue
        except OSError as error:
            unreadable.append({"pid": int(path.name), "errno": error.errno})
            continue
        if name.lower().startswith("metal gear"):
            found.append(int(path.name))
    if unreadable:
        raise RuntimeError("Process discovery incomplete: unreadable comm entries=" + str(len(unreadable)))
    if len(found) != 1:
        raise RuntimeError("Expected exactly one existing MGR comm; found " + str(len(found)))
    pid = found[0]
    identity = process_stat(pid)
    prefix = private_prefix(pid)
    return pid, identity, prefix


def tids(pid):
    result = {}
    for path in Path(f"/proc/{pid}/task").iterdir():
        if path.name.isdigit():
            try:
                result[int(path.name)] = comm(pid, int(path.name))
            except (FileNotFoundError, ProcessLookupError):
                pass
    return result


def maps(pid):
    result = []
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(None, 5)
        start, end = (int(x, 16) for x in fields[0].split("-"))
        result.append({"start": start, "end": end, "permissions": fields[1],
                       "offset": int(fields[2], 16), "path": fields[5] if len(fields) > 5 else "[anonymous]"})
    return sorted(result, key=lambda item: item["start"])


def mapping_at(snapshot, ip, starts):
    index = bisect.bisect_right(starts, ip) - 1
    return snapshot[index] if index >= 0 and ip < snapshot[index]["end"] else None


def mapping_json(mapping, ip):
    if mapping is None:
        return None
    return {"path": mapping["path"], "start": hex(mapping["start"]),
            "end": hex(mapping["end"]), "permissions": mapping["permissions"],
            "file_offset": hex(mapping["offset"] + ip - mapping["start"]),
            "mapping_offset": hex(ip - mapping["start"])}


def ring_bytes(buffer, offset, size, tail, count):
    first = tail % size
    split = min(count, size - first)
    return buffer[offset + first:offset + first + split] + buffer[offset:offset + count - split]


def decode(data, pid, tid):
    """PERF_SAMPLE_IP|PERF_SAMPLE_TID only. Never invent samples after corruption."""
    samples = collections.Counter()
    stats = collections.Counter()
    cursor = 0
    while cursor < len(data):
        if len(data) - cursor < HEADER.size:
            stats["malformed_records"] += 1
            break
        kind, misc, length = HEADER.unpack_from(data, cursor)
        if length < HEADER.size or length > len(data) - cursor:
            stats["malformed_records"] += 1
            break
        body = data[cursor + HEADER.size:cursor + length]
        minimum = {SAMPLE: 16, LOST: 16, LOST_SAMPLES: 8}.get(kind, 0)
        if len(body) < minimum:
            stats["malformed_records"] += 1
            break
        if kind == SAMPLE:
            if len(body) < 16:
                stats["malformed_records"] += 1
            else:
                ip, sample_pid, sample_tid = struct.unpack_from("=QII", body)
                if sample_pid != pid or sample_tid != tid:
                    stats["unexpected_process_samples"] += 1
                else:
                    samples[(sample_tid, ip)] += 1
                    stats["samples"] += 1
        elif kind == LOST:
            if len(body) < 16:
                stats["malformed_records"] += 1
            else:
                stats["lost_events"] += struct.unpack_from("=QQ", body)[1]
        elif kind == LOST_SAMPLES:
            if len(body) < 8:
                stats["malformed_records"] += 1
            else:
                stats["lost_events"] += struct.unpack_from("=Q", body)[0]
        elif kind in (5, 6):
            stats["throttle_records" if kind == 5 else "unthrottle_records"] += 1
        else:
            stats["unparsed_record_type_" + str(kind)] += 1
        cursor += length
    return samples, stats


class Ring:
    def __init__(self, libc, syscall_number, atomic, pid, tid, pages, frequency):
        self.atomic, self.pid, self.tid = atomic, pid, tid
        self.fd, self.buffer = -1, None
        attr = PerfAttr()
        attr.type, attr.size, attr.config = 1, ctypes.sizeof(PerfAttr), 0  # SOFTWARE, CPU_CLOCK
        attr.sample_freq, attr.sample_type = frequency, 3  # IP | TID
        attr.flags = 1 | (1 << 5) | (1 << 6) | (1 << 10)  # disabled, exclude_kernel/hv, freq
        attr.wakeup_events = 1
        self.fd = libc.syscall(ctypes.c_long(syscall_number), ctypes.byref(attr),
                               ctypes.c_int(tid), ctypes.c_int(-1), ctypes.c_int(-1), ctypes.c_ulong(8))
        if self.fd < 0:
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        try:
            page = os.sysconf("SC_PAGESIZE")
            self.buffer = mmap.mmap(self.fd, (pages + 1) * page, flags=mmap.MAP_SHARED,
                                    prot=mmap.PROT_READ | mmap.PROT_WRITE)
            self.address = ctypes.addressof(ctypes.c_char.from_buffer(self.buffer))
            self.offset = struct.unpack_from("=Q", self.buffer, DATA_OFFSET)[0] or page
            self.size = struct.unpack_from("=Q", self.buffer, DATA_SIZE)[0] or pages * page
            if self.offset < page or not self.size or self.size & (self.size - 1) or self.offset + self.size > len(self.buffer):
                raise RuntimeError("Invalid perf mmap ring geometry")
            self.tail = atomic.acquire(self.address + TAIL)
        except Exception:
            self.close()
            raise

    def enable(self):
        fcntl.ioctl(self.fd, 0x2403, 0)  # PERF_EVENT_IOC_RESET
        fcntl.ioctl(self.fd, 0x2400, 0)  # PERF_EVENT_IOC_ENABLE

    def disable(self):
        if self.fd >= 0:
            fcntl.ioctl(self.fd, 0x2401, 0)  # PERF_EVENT_IOC_DISABLE

    def drain(self):
        head = self.atomic.acquire(self.address + HEAD)
        available = head - self.tail
        if available < 0 or available > self.size:
            samples, stats = collections.Counter(), collections.Counter(
                ring_overruns=1, discarded_ring_bytes=max(0, available))
        else:
            samples, stats = decode(ring_bytes(self.buffer, self.offset, self.size, self.tail, available), self.pid, self.tid)
        self.tail = head
        self.atomic.release(self.address + TAIL, head)
        return samples, stats

    def close(self):
        if self.buffer is not None:
            self.buffer.close()
            self.buffer = None
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1


def sample(pid, identity, prefix, args):
    machine = platform.machine().lower()
    number = {"x86_64": 298, "amd64": 298, "aarch64": 241, "arm64": 241}.get(machine)
    if number is None:
        raise RuntimeError("Unsupported perf_event_open syscall architecture: " + machine)
    atomic = Atomic()
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall.restype = ctypes.c_long
    initial_tids, initial_maps = tids(pid), maps(pid)
    if not initial_tids or len(initial_tids) > 256:
        raise RuntimeError("Thread snapshot empty or exceeds bounded256 threads")
    mapped_bytes = (args.pages + 1) * os.sysconf("SC_PAGESIZE") * len(initial_tids)
    if mapped_bytes > 32 * 1024 * 1024:
        raise RuntimeError("Total perf ring mappings exceed bounded32MiB; reduce --pages")
    rings, errors, counts, stats = [], [], collections.Counter(), collections.Counter()
    started = time.monotonic()
    try:
        for tid in sorted(initial_tids):
            try:
                rings.append(Ring(libc, number, atomic, pid, tid, args.pages, args.frequency))
            except (OSError, RuntimeError) as error:
                errors.append({"tid": tid, "errno": getattr(error, "errno", None), "error": str(error)})
        if not rings:
            return {"status": "unsupported", "pid": pid, "samples": 0, "incomplete": True,
                    "mode": "synthetic" if args.synthetic else "private_mgr",
                    "requested_frequency_hz": args.frequency, "requested_seconds": args.seconds,
                    "event_open_errors": errors, "reason": "No readable perf_event CPU_CLOCK rings; no install/settings change attempted"}, 2
        for ring in rings:
            ring.enable()
        started = time.monotonic()
        deadline = started + args.seconds
        while time.monotonic() < deadline:
            for ring in rings:
                values, extra = ring.drain()
                counts.update(values)
                stats.update(extra)
            time.sleep(min(.02, max(0, deadline - time.monotonic())))
        for ring in rings:
            ring.disable()
        for ring in rings:
            values, extra = ring.drain()
            counts.update(values)
            stats.update(extra)
    finally:
        for ring in rings:
            try:
                ring.disable()
            except OSError:
                pass
            ring.close()
    elapsed = time.monotonic() - started
    identity_ok, process_error = True, None
    try:
        if process_stat(pid)["start_ticks"] != identity["start_ticks"]:
            raise RuntimeError("PID identity changed during collection")
        if not args.synthetic:
            private_prefix(pid)
        final_tids, final_maps = tids(pid), maps(pid)
    except (OSError, RuntimeError) as error:
        identity_ok, process_error = False, str(error)
        final_tids, final_maps = {}, []
    rows, module_totals = [], collections.Counter()
    before_starts = [item["start"] for item in initial_maps]
    after_starts = [item["start"] for item in final_maps]
    for (tid, ip), count in counts.most_common():
        before, after = mapping_at(initial_maps, ip, before_starts), mapping_at(final_maps, ip, after_starts)
        stable = before == after and before is not None
        selected = before if stable else after if before is None else before if after is None else None
        mapping = mapping_json(selected, ip)
        state = "stable" if stable else "before_only" if after is None and before else "after_only" if before is None and after else "changed_or_unmapped"
        row = {"tid": tid, "comm": initial_tids[tid], "ip": hex(ip), "samples": count,
               "mapping_state": state, "mapping": mapping}
        if before and after and not stable:
            row["before"], row["after"] = mapping_json(before, ip), mapping_json(after, ip)
        rows.append(row)
        module_totals[(tid, mapping["path"] if mapping else "[unresolved]")] += count
    new_tids = sorted(set(final_tids) - set(initial_tids))
    reasons = []
    if errors: reasons.append("some thread events could not open")
    if not identity_ok: reasons.append("target identity/prefix unavailable or changed")
    if new_tids: reasons.append("new threads were not sampled")
    if not counts: reasons.append("no user IP samples collected")
    if any(value for key, value in stats.items() if key != "samples"):
        reasons.append("lost/overrun/malformed/throttle/unparsed perf records observed")
    if any(row["mapping_state"] != "stable" for row in rows):
        reasons.append("some sampled IP mappings changed or are unresolved")
    output = {"status": "ok" if not reasons else "partial", "mode": "synthetic" if args.synthetic else "private_mgr",
              "pid": pid, "process_comm": initial_tids.get(pid),
              "process_start_ticks": identity["start_ticks"], "private_prefix": prefix,
              "requested_seconds": args.seconds, "collection_seconds": elapsed,
              "requested_frequency_hz": args.frequency, "event": "PERF_TYPE_SOFTWARE/PERF_COUNT_SW_CPU_CLOCK",
              "sample_fields": ["IP", "TID"], "exclude_kernel": True, "exclude_hv": True,
              "ring_pages_per_thread": args.pages, "ring_mapped_bytes": mapped_bytes,
              "lost_events": stats["lost_events"], "ring_overruns": stats["ring_overruns"],
              "sampled_tids": sorted(ring.tid for ring in rings),
              "initial_thread_count": len(initial_tids), "new_tids_not_sampled": new_tids,
              "exited_tids": sorted(set(initial_tids) - set(final_tids)), "event_open_errors": errors,
              "record_counts": dict(stats), "samples": sum(counts.values()), "incomplete": bool(reasons),
              "incomplete_reasons": reasons, "process_end_error": process_error,
              "top_ips": rows[:args.top], "unique_ip_tid_pairs": len(rows),
              "module_samples": [{"tid": tid, "comm": initial_tids[tid], "module": path, "samples": count}
                                 for (tid, path), count in module_totals.most_common()],
              "scope": "User CPU_CLOCK IP sample counts; not wall-time, callchain or native/AOT execution percentage"}
    return output, 0


def self_test():
    pid, tid, ip = 100, 101, 0x12345678
    record = HEADER.pack(SAMPLE, 2, 24) + struct.pack("=QII", ip, pid, tid)
    lost = HEADER.pack(LOST, 0, 24) + struct.pack("=QQ", 7, 11)
    lost_samples = HEADER.pack(LOST_SAMPLES, 0, 16) + struct.pack("=Q", 5)
    values, stats = decode(record + lost + lost_samples, pid, tid)
    assert values[(tid, ip)] == 1 and stats["lost_events"] == 16
    data = bytearray(64)
    tail = 56
    for index, value in enumerate(record):
        data[(tail + index) % len(data)] = value
    assert ring_bytes(data, 0, 64, tail, len(record)) == record
    assert decode(ring_bytes(data, 0, 64, tail, len(record)), pid, tid)[0] == values
    assert decode(HEADER.pack(SAMPLE, 0, 0), pid, tid)[1]["malformed_records"] == 1
    assert decode(record[:-1], pid, tid)[1]["malformed_records"] == 1
    assert decode(record, pid + 1, tid)[1]["unexpected_process_samples"] == 1
    assert decode(HEADER.pack(13, 0, 8), pid, tid)[1]["malformed_records"] == 1
    atomic = Atomic()
    value = ctypes.c_uint64(17)
    assert atomic.acquire(ctypes.addressof(value)) == 17
    atomic.release(ctypes.addressof(value), 23)
    assert value.value == 23
    fixture = Ring.__new__(Ring)
    fixture.atomic, fixture.pid, fixture.tid, fixture.fd = atomic, pid, tid, -1
    fixture.offset, fixture.size, fixture.tail = 4096, 64, tail
    fixture.buffer = mmap.mmap(-1, fixture.offset + fixture.size)
    fixture.address = ctypes.addressof(ctypes.c_char.from_buffer(fixture.buffer))
    try:
        fixture.buffer[fixture.offset:] = data
        atomic.release(fixture.address + HEAD, tail + len(record))
        atomic.release(fixture.address + TAIL, tail)
        assert fixture.drain()[0][(tid, ip)] == 1
        assert atomic.acquire(fixture.address + TAIL) == tail + len(record)
        atomic.release(fixture.address + HEAD, fixture.tail + 65)
        values, extra = fixture.drain()
        assert not values and extra["ring_overruns"] == 1 and extra["discarded_ring_bytes"] == 65
        assert atomic.acquire(fixture.address + TAIL) == fixture.tail
    finally:
        fixture.close()
    return {"status": "self_test_pass", "synthetic_only": True,
            "checks": ["packed IP/TID", "lost and lost_samples", "wrapped ring", "malformed sizes", "wrong process", "acquire/release atomic ABI", "mmap ring drain/tail", "overrun discards without fabricated IPs"],
            "actual_perf_sampling_exercised": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=float, default=5)
    parser.add_argument("--frequency", type=int, default=199)
    parser.add_argument("--pages", type=int, default=16)
    parser.add_argument("--top", type=int, default=256)
    parser.add_argument("--synthetic", action="store_true")
    parser.add_argument("--pid", type=int)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    child = None
    try:
        if not 0 < args.seconds <= 10 or not 1 <= args.frequency <= 499:
            raise RuntimeError("Duration must be<=10 seconds; frequency1..499Hz")
        if args.pages < 1 or args.pages > 128 or args.pages & (args.pages - 1):
            raise RuntimeError("Ring pages must be a power of two1..128")
        if not 1 <= args.top <= 4096:
            raise RuntimeError("Top IP limit must be1..4096")
        if args.pid is not None and not args.synthetic:
            raise RuntimeError("--pid is permitted only with explicit --synthetic for an own direct child")
        if args.self_test:
            output, status = self_test(), 0
        elif args.synthetic:
            if args.pid is None:
                source = "import os,select,sys,time\nx=0\ndeadline=time.monotonic()+12\nwhile time.monotonic()<deadline:\n if select.select([sys.stdin],[],[],0)[0] and not os.read(0,1): break\n for i in range(10000): x=(x*33+i)&0xffffffff\n"
                child = subprocess.Popen([sys.executable, "-c", source], stdin=subprocess.PIPE,
                                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                pid = child.pid
            else:
                pid = args.pid
            identity = process_stat(pid)
            if identity["parent_pid"] != os.getpid():
                raise RuntimeError("Synthetic PID must be this sampler's own direct child")
            if comm(pid).lower().startswith("metal gear"):
                raise RuntimeError("Synthetic mode cannot sample an MGR process")
            output, status = sample(pid, identity, None, args)
        else:
            pid, identity, prefix = discover_game()
            output, status = sample(pid, identity, prefix, args)
        print(json.dumps(output, indent=2))
        return status
    except (OSError, RuntimeError, ValueError, AssertionError) as error:
        print(json.dumps({"status": "error", "error": str(error), "errno": getattr(error, "errno", None),
                          "incomplete": True, "game_started": False, "settings_changed": False}), file=sys.stderr)
        return 2
    finally:
        if child is not None:
            child.stdin.close()  # Cooperative EOF; no signals, even in synthetic mode.
            try:
                child.wait(timeout=2)
            except subprocess.TimeoutExpired:
                print("Synthetic child has a bounded independent deadline; no signal sent", file=sys.stderr)


if __name__ == "__main__":
    raise SystemExit(main())
