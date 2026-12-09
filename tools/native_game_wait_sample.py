#!/usr/bin/env python3
"""Bounded read-only /proc wait sampler for one existing private AArch64 MGR.

No ptrace, signals, perf, launches, affinity changes or target writes. Futex
memory snapshots are best-effort observations, never atomic wait ownership.
"""
import argparse
import bisect
import collections
import hashlib
import json
import os
from pathlib import Path
import platform
import struct
import sys
import time

BASE = '$HOME/mgr-aot'
PREFIX = BASE + '/compatdata/pfx'
WAITV = 449  # Linux asm-generic syscall ABI; accepted only on AArch64.
WAIT_STRUCT = struct.Struct('<QQII')
MAX_VECTOR = 128


class MappingSnapshot(list):
    def __init__(self, rows):
        super().__init__(rows)
        self.starts = [row['start'] for row in rows]
        self.address_cache = {}


def parse_stat(text):
    end = text.rfind(')')
    fields = text[end + 2:].split()
    if end < 0 or len(fields) < 37:
        raise ValueError('Incomplete task stat')
    return {'comm': text[text.find('(') + 1:end], 'state': fields[0],
            'parent_pid': int(fields[1]), 'start_ticks': int(fields[19]),
            'user_ticks': int(fields[11]), 'system_ticks': int(fields[12]),
            'last_cpu': int(fields[36])}


def stat(pid, tid=None):
    path = f'/proc/{pid}/stat' if tid is None else f'/proc/{pid}/task/{tid}/stat'
    return parse_stat(Path(path).read_text())


def private_prefix(pid):
    # Select exactly the needed variable. No unrelated values are retained or
    # returned. Stop at WINEPREFIX, with an explicit total-read bound.
    prefix = None
    with open(f'/proc/{pid}/environ', 'rb', buffering=4096) as stream:
        pending, total = b'', 0
        while total < 256 * 1024:
            chunk = stream.read(min(4096, 256 * 1024 - total))
            if not chunk:
                break
            total += len(chunk)
            records = (pending + chunk).split(b'\0')
            pending = records.pop()
            for item in records:
                if len(item) > 65536:
                    raise RuntimeError('Environment entry exceeds guard bound')
                if item.startswith(b'WINEPREFIX='):
                    prefix = os.fsdecode(item[len(b'WINEPREFIX='):])
                    break
            if prefix is not None:
                break
            if len(pending) > 65536:
                raise RuntimeError('Environment entry exceeds guard bound')
    if prefix is None or not os.path.isabs(prefix):
        raise RuntimeError('Private WINEPREFIX not found within guard bound')
    if os.path.realpath(prefix) != os.path.realpath(PREFIX):
        raise RuntimeError('Existing game uses a different WINEPREFIX')
    return prefix


def discover_game():
    found = []
    for path in Path('/proc').iterdir():
        if not path.name.isdigit():
            continue
        try:
            name = (path / 'comm').read_text().strip()
        except (FileNotFoundError, ProcessLookupError):
            continue
        if name.lower().startswith('metal gear'):
            found.append(int(path.name))
    if len(found) != 1:
        raise RuntimeError(f'Expected exactly one existing MGR process; found {len(found)}')
    return found[0]


def guard(pid, start_ticks, prefix, check_unique=True):
    if check_unique and discover_game() != pid:
        raise RuntimeError('MGR process count/identity changed')
    if stat(pid)['start_ticks'] != start_ticks:
        raise RuntimeError('MGR process identity/count changed')
    if private_prefix(pid) != prefix:
        raise RuntimeError('Private prefix identity changed')


def parse_maps(text):
    result = []
    for line in text.splitlines():
        fields = line.split(None, 5)
        start, end = (int(v, 16) for v in fields[0].split('-'))
        result.append({'start': start, 'end': end, 'permissions': fields[1],
                       'offset': int(fields[2], 16),
                       'path': fields[5] if len(fields) > 5 else '[anonymous]'})
    return MappingSnapshot(sorted(result, key=lambda row: row['start']))


def mapping_at(maps, address):
    starts = maps.starts if isinstance(maps, MappingSnapshot) else [row['start'] for row in maps]
    index = bisect.bisect_right(starts, address) - 1
    return maps[index] if index >= 0 and address < maps[index]['end'] else None


def address_info(maps, address):
    if isinstance(maps, MappingSnapshot) and address in maps.address_cache:
        return maps.address_cache[address]
    row = mapping_at(maps, address)
    result = {'address': hex(address)}
    if row:
        result.update(path=row['path'], mapping_start=hex(row['start']),
                      mapping_end=hex(row['end']), permissions=row['permissions'],
                      file_offset=hex(row['offset'] + address - row['start']))
    else:
        result['mapping'] = None
    if row is None or row['path'] == '[anonymous]' or row['path'].startswith('[anon:'):
        starts = maps.starts if isinstance(maps, MappingSnapshot) else [item['start'] for item in maps]
        index = bisect.bisect_right(starts, address) - 1
        result['adjacent_mappings'] = [
            {'start': hex(item['start']), 'end': hex(item['end']), 'path': item['path'],
             'permissions': item['permissions']}
            for i in (index - 1, index + 1) if 0 <= i < len(maps)
            for item in [maps[i]]]
    if isinstance(maps, MappingSnapshot):
        maps.address_cache[address] = result
    return result


def parse_syscall(text):
    parts = text.split()
    if parts == ['running']:
        return {'kind': 'running'}
    if len(parts) == 3 and parts[0] == '-1':
        return {'kind': 'not_in_syscall', 'sp': int(parts[1], 0), 'pc': int(parts[2], 0)}
    if len(parts) != 9:
        raise ValueError('Unexpected /proc syscall format')
    return {'kind': 'syscall', 'number': int(parts[0], 0),
            'args': [int(v, 0) for v in parts[1:7]],
            'sp': int(parts[7], 0), 'pc': int(parts[8], 0)}


def read_task(pid, tid):
    root = Path(f'/proc/{pid}/task/{tid}')
    snapshot_begin_ns = time.monotonic_ns()
    before = parse_stat((root / 'stat').read_text())
    sched = [int(v) for v in (root / 'schedstat').read_text().split()]
    status = {}
    for line in (root / 'status').read_text().splitlines():
        key, _, value = line.partition(':')
        if key in ('voluntary_ctxt_switches', 'nonvoluntary_ctxt_switches'):
            status[key] = int(value.strip())
        elif key == 'Cpus_allowed_list':
            status[key] = value.strip()
    after = parse_stat((root / 'stat').read_text())
    if after['start_ticks'] != before['start_ticks']:
        raise RuntimeError('Task identity changed during snapshot')
    return dict(after, tid=tid, scheduler_runtime_ns=sched[0],
                scheduler_delay_ns=sched[1], scheduler_timeslices=sched[2],
                snapshot_begin_monotonic_ns=snapshot_begin_ns,
                snapshot_end_monotonic_ns=time.monotonic_ns(), **status)


def all_tasks(pid):
    result, errors = {}, []
    for path in Path(f'/proc/{pid}/task').iterdir():
        if path.name.isdigit():
            try:
                result[int(path.name)] = read_task(pid, int(path.name))
            except (OSError, ValueError, RuntimeError) as error:
                errors.append({'tid': int(path.name), 'error': type(error).__name__,
                               'errno': getattr(error, 'errno', None)})
    if len(result) > 256:
        raise RuntimeError('Task count exceeds bounded sampler limit')
    return result, errors


def read_memory(fd, maps, address, size):
    row = mapping_at(maps, address)
    if not row or 'r' not in row['permissions'] or size < 0 or address + size > row['end']:
        raise ValueError('Requested futex bytes not in one readable mapping')
    data = os.pread(fd, size, address)
    if len(data) != size:
        raise OSError('Short futex memory read')
    return data


def wait_vector(fd, maps, call, monotonic_ns):
    args = call['args']
    pointer, count, flags, timeout, clock_id = args[:5]
    if not 1 <= count <= MAX_VECTOR:
        raise ValueError('futex_waitv vector count outside 1..128')
    vector = read_memory(fd, maps, pointer, count * WAIT_STRUCT.size)
    result = {'vector_address': address_info(maps, pointer), 'count': count,
              'syscall_flags': flags, 'clock_id': clock_id,
              'snapshot_monotonic_ns': monotonic_ns, 'entries': []}
    for index, (expected, address, entry_flags, reserved) in enumerate(WAIT_STRUCT.iter_unpack(vector)):
        entry = {'index': index, 'expected_value': expected,
                 'uaddr': address_info(maps, address), 'flags': entry_flags,
                 'reserved': reserved}
        # FUTEX_32 is currently the only supported waitv size flag. Do not
        # guess that missing FUTEX_32 means an eight-byte kernel futex.
        size = 4 if entry_flags & 2 else None
        entry['value_size'] = size
        if size:
            try:
                current = int.from_bytes(read_memory(fd, maps, address, size), 'little')
                entry.update(current_value=current, equal_expected_at_read=current == expected)
            except (OSError, ValueError) as error:
                entry['value_read_error'] = str(error)
        else:
            entry['value_read_error'] = 'Unsupported waitv size flags; no value read'
        result['entries'].append(entry)
    if timeout:
        result['timeout_address'] = address_info(maps, timeout)
        try:
            sec, nsec = struct.unpack('<qq', read_memory(fd, maps, timeout, 16))
            result['absolute_timeout'] = {'seconds': sec, 'nanoseconds': nsec}
            clock = time.CLOCK_MONOTONIC if clock_id == 1 else time.CLOCK_REALTIME if clock_id == 0 else None
            if clock is not None:
                now = time.clock_gettime_ns(clock)
                result['timeout_clock_now_ns'] = now
                result['timeout_remaining_ns_at_read'] = sec * 1000000000 + nsec - now
        except (OSError, ValueError) as error:
            result['timeout_read_error'] = str(error)
    else:
        result['absolute_timeout'] = None
    return result


def task_delta(before, after, elapsed_ns):
    if before['start_ticks'] != after['start_ticks']:
        return {'identity_changed': True}
    keys = ('scheduler_runtime_ns', 'scheduler_delay_ns', 'scheduler_timeslices',
            'user_ticks', 'system_ticks', 'voluntary_ctxt_switches', 'nonvoluntary_ctxt_switches')
    result = {key: after[key] - before[key] for key in keys if key in before and key in after}
    if 'snapshot_begin_monotonic_ns' in before and 'snapshot_begin_monotonic_ns' in after:
        elapsed_ns = ((after['snapshot_begin_monotonic_ns'] + after['snapshot_end_monotonic_ns']) // 2 -
                      (before['snapshot_begin_monotonic_ns'] + before['snapshot_end_monotonic_ns']) // 2)
    result['counter_interval_ns'] = elapsed_ns
    result['cpu_percent_one_core'] = 100 * result['scheduler_runtime_ns'] / elapsed_ns
    result['scheduler_delay_percent_wall'] = 100 * result['scheduler_delay_ns'] / elapsed_ns
    return result


def vector_key(vector):
    """One logical vector identity, irrespective of changing timed deadlines."""
    return (vector['vector_address']['address'], vector['count'], vector['syscall_flags'],
            vector['clock_id'], vector.get('timeout_address', {}).get('address'),
            tuple((entry['expected_value'], entry['uaddr']['address'], entry['flags'], entry['reserved'])
                  for entry in vector['entries']))


def aggregate_vector(record, observation):
    record['observations'] = record.get('observations', 0) + 1
    record['last_observed_monotonic_ns'] = observation['snapshot_monotonic_ns']
    remaining = observation.get('timeout_remaining_ns_at_read')
    if remaining is not None:
        record['timeout_remaining_ns_min'] = min(record.get('timeout_remaining_ns_min', remaining), remaining)
        record['timeout_remaining_ns_max'] = max(record.get('timeout_remaining_ns_max', remaining), remaining)
        record['last_absolute_timeout'] = observation.get('absolute_timeout')
    for target, current in zip(record['entries'], observation['entries']):
        value = current.get('current_value')
        if value is not None:
            target['current_value_min'] = min(target.get('current_value_min', value), value)
            target['current_value_max'] = max(target.get('current_value_max', value), value)
            target['equal_expected_observations'] = target.get('equal_expected_observations', 0) + int(current.get('equal_expected_at_read', False))


def sample(args):
    machine = platform.machine().lower()
    if machine not in ('aarch64', 'arm64'):
        raise RuntimeError('Syscall449 decoding is restricted to native Linux AArch64')
    pid = discover_game()
    if args.pid is not None and args.pid != pid:
        raise RuntimeError('Requested PID differs from unique MGR process')
    identity = stat(pid)
    if args.expect_start is not None and args.expect_start != identity['start_ticks']:
        raise RuntimeError('Requested process start identity differs')
    prefix = private_prefix(pid)
    guard_costs = collections.Counter()
    def timed_guard(check_unique):
        cpu_start, wall_start = time.process_time_ns(), time.monotonic_ns()
        kind = 'full' if check_unique else 'selected'
        try:
            guard(pid, identity['start_ticks'], prefix, check_unique=check_unique)
        finally:
            guard_costs[kind + '_calls'] += 1
            guard_costs[kind + '_cpu_ns'] += time.process_time_ns() - cpu_start
            guard_costs[kind + '_wall_ns'] += time.monotonic_ns() - wall_start
    initial, initial_errors = all_tasks(pid)
    start_ns = time.monotonic_ns()
    sampler_cpu_start = time.process_time_ns()
    # Brief read-only selection interval is included in the duration, rather
    # than selecting busy threads from lifetime CPU totals.
    if args.threads > 1:
        time.sleep(min(0.15, args.seconds / 10))
        selected_at, selection_errors = all_tasks(pid)
    else:
        selected_at, selection_errors = initial, []
    candidates = [tid for tid in selected_at if tid in initial and
                  selected_at[tid]['start_ticks'] == initial[tid]['start_ticks']]
    ranked = sorted(candidates, key=lambda tid: selected_at[tid]['scheduler_runtime_ns'] -
                    initial[tid]['scheduler_runtime_ns'], reverse=True)
    selected = [pid] + [tid for tid in ranked if tid != pid][:args.threads - 1]
    for tid in args.tid:
        if tid not in selected_at:
            raise RuntimeError('Explicit TID does not belong to selected MGR')
        if tid not in selected:
            selected.append(tid)
    if len(selected) > 8:
        raise RuntimeError('Selected task count exceeds 8')
    timed_guard(True)
    maps_text = Path(f'/proc/{pid}/maps').read_text()
    maps = parse_maps(maps_text)
    map_snapshots = [{'monotonic_ns': time.monotonic_ns(),
                      'sha256': hashlib.sha256(maps_text.encode()).hexdigest(), 'maps': maps}]
    mem_fd, mem_error = None, None
    try:
        mem_fd = os.open(f'/proc/{pid}/mem', os.O_RDONLY | os.O_CLOEXEC)
    except OSError as error:
        mem_error = {'errno': error.errno, 'error': str(error)}
    report = {'schema': 'mgr-native-wait-sample-v1', 'pid': pid, 'process_identity': identity,
              'private_prefix': prefix, 'architecture': machine,
              'requested_seconds': args.seconds, 'requested_frequency_hz': args.hz,
              'selected_tids': selected, 'selection_interval_ns': time.monotonic_ns() - start_ns,
              'initial_tasks': list(initial.values()), 'initial_task_errors': initial_errors,
              'selection_task_errors': selection_errors, 'memory_access_error': mem_error,
              'maps_snapshots': map_snapshots, 'samples': [], 'wait_vectors': [], 'errors': [],
              'sampler_source_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              'limitations': ['Point frequency is not measured blocked wall time or per-frame occupancy.',
                             'last_cpu is last placement, not proof a sleeping task ran there during the sample.',
                             'Proc syscall, task stat and futex memory reads are not atomic with the target.',
                             'Matching syscall snapshots reduce races but cannot exclude ABA/reused futex objects.',
                             'A futex address in anonymous/FEX/Wine/native memory does not establish logical ownership.',
                             'The selection interval is included in elapsed time but has no syscall point samples.',
                             'Only FUTEX_32 waitv entries have current values decoded.']}
    histories = {tid: {'syscall': collections.Counter(), 'state': collections.Counter(),
                       'last_cpu': collections.Counter(), 'wchan': collections.Counter()} for tid in selected}
    vectors = {}
    deadline = start_ns + int(args.seconds * 1e9)
    period = 1e9 / args.hz
    next_sample = time.monotonic_ns()
    next_guard = next_sample
    cycles, skipped, vector_limit, error_count = 0, 0, 0, 0
    try:
        while time.monotonic_ns() < deadline:
            now = time.monotonic_ns()
            if now < next_sample:
                time.sleep(min((next_sample - now) / 1e9, 0.02))
                continue
            if now >= next_guard:
                timed_guard(False)
                next_guard = now + 500000000
            cycles += 1
            for tid in selected:
                root = Path(f'/proc/{pid}/task/{tid}')
                timestamp = time.monotonic_ns()
                try:
                    call = parse_syscall((root / 'syscall').read_text())
                    row = {'monotonic_ns': timestamp, 'tid': tid, 'syscall': call,
                           'maps_snapshot_index': len(map_snapshots) - 1}
                    histories[tid]['syscall'][str(call.get('number', call['kind']))] += 1
                    if cycles == 1 or cycles % 10 == 0:
                        task = parse_stat((root / 'stat').read_text())
                        if task['start_ticks'] != selected_at[tid]['start_ticks']:
                            raise RuntimeError('Selected task identity changed')
                        row.update(state=task['state'], last_cpu=task['last_cpu'])
                        for kind, value in [('state', task['state']), ('last_cpu', task['last_cpu'])]:
                            histories[tid][kind][str(value)] += 1
                        if call['kind'] != 'running':
                            row['wchan'] = (root / 'wchan').read_text().strip()
                            histories[tid]['wchan'][row['wchan']] += 1
                    if 'pc' in call:
                        row['pc_mapping'] = address_info(maps, call['pc'])
                        row['sp_mapping'] = address_info(maps, call['sp'])
                    if call.get('number') == WAITV and mem_fd is not None:
                        try:
                            vector = wait_vector(mem_fd, maps, call, timestamp)
                            after_call = parse_syscall((root / 'syscall').read_text())
                            stable = call == after_call
                            row['syscall_unchanged_after_vector_read'] = stable
                            if stable:
                                key = vector_key(vector)
                                if key not in vectors and len(vectors) < 128:
                                    index = len(vectors)
                                    vectors[key] = index
                                    report['wait_vectors'].append(vector)
                                if key in vectors:
                                    row['wait_vector_index'] = vectors[key]
                                    aggregate_vector(report['wait_vectors'][vectors[key]], vector)
                                    row['wait_current_values'] = [entry.get('current_value') for entry in vector['entries']]
                                    if 'timeout_remaining_ns_at_read' in vector:
                                        row['timeout_remaining_ns_at_read'] = vector['timeout_remaining_ns_at_read']
                                        row['absolute_timeout'] = vector.get('absolute_timeout')
                                else:
                                    vector_limit += 1
                                    row['wait_vector_omitted_unique_limit'] = True
                        except (OSError, ValueError) as error:
                            row['wait_vector_error'] = str(error)
                    report['samples'].append(row)
                except (OSError, ValueError, RuntimeError) as error:
                    error_count += 1
                    if len(report['errors']) < 256:
                        report['errors'].append({'tid': tid, 'monotonic_ns': timestamp,
                                                 'error': str(error), 'errno': getattr(error, 'errno', None)})
            end_cycle = time.monotonic_ns()
            next_sample += int(period)
            if next_sample < end_cycle:
                lost = int((end_cycle - next_sample) // period) + 1
                skipped += lost
                next_sample += int(lost * period)
    except (OSError, RuntimeError) as error:
        report['abort_error'] = str(error)
    finally:
        if mem_fd is not None:
            os.close(mem_fd)
    finish_ns = time.monotonic_ns()
    report.update(start_monotonic_ns=start_ns, end_monotonic_ns=finish_ns,
                  elapsed_ns=finish_ns - start_ns, sample_cycles=cycles,
                  missed_sampling_deadlines=skipped, unique_vector_limit_omissions=vector_limit,
                  sampler_cpu_ns=time.process_time_ns() - sampler_cpu_start,
                  task_sample_error_count=error_count, task_sample_errors_retained=len(report['errors']))
    try:
        timed_guard(True)
        final, final_errors = all_tasks(pid)
        final_text = Path(f'/proc/{pid}/maps').read_text()
        final_digest = hashlib.sha256(final_text.encode()).hexdigest()
        if final_digest != map_snapshots[-1]['sha256']:
            map_snapshots.append({'monotonic_ns': time.monotonic_ns(), 'sha256': final_digest,
                                  'maps': parse_maps(final_text)})
        report['final_tasks'] = list(final.values())
        report['final_task_errors'] = final_errors
        report['thread_deltas'] = [dict(tid=tid, comm=after['comm'],
             **task_delta(initial[tid], after, finish_ns - start_ns))
             for tid, after in final.items() if tid in initial]
        report['new_tids'] = sorted(set(final) - set(initial))
        report['exited_tids'] = sorted(set(initial) - set(final))
        report['final_guard_passed'] = True
    except (OSError, RuntimeError) as error:
        report['final_guard_passed'] = False
        report['final_error'] = str(error)
    report['maps_changed'] = len(map_snapshots) > 1
    report['guard_costs'] = dict(guard_costs)
    report['process_count_guard_scope'] = 'Full unique-MGR discovery at startup/end only; intermediate guards check selected PID start ticks and private prefix every500ms. A second process appearing and exiting entirely between endpoint scans is not excluded.'
    report['mapping_attribution_scope'] = 'Initial maps only during sampling; final maps detect changes without timing their start. Cached address attribution may be stale if maps_changed.'
    report['histograms'] = {str(tid): {kind: dict(counts) for kind, counts in data.items()}
                            for tid, data in histories.items()}
    return report


def self_test():
    import io
    import tempfile
    import unittest
    from unittest.mock import patch
    class Tests(unittest.TestCase):
        def test_stat_and_task_identity(self):
            fields = ['S', '2'] + ['0'] * 50
            fields[11], fields[12], fields[19], fields[36] = '5', '7', '123', '6'
            row = parse_stat('42 (thread (name)) ' + ' '.join(fields))
            self.assertEqual((row['comm'], row['start_ticks'], row['last_cpu']), ('thread (name)', 123, 6))
            self.assertTrue(task_delta(row, dict(row, start_ticks=124), 1)['identity_changed'])
        def test_syscall(self):
            call = parse_syscall('449 0x1000 0x2 0 0x3000 1 0 0x4000 0x5000')
            self.assertEqual(call['args'][:2], [4096, 2])
            self.assertEqual(parse_syscall('running'), {'kind': 'running'})
            self.assertEqual(parse_syscall('-1 0x1000 0x2000')['pc'], 8192)
            with self.assertRaises(ValueError): parse_syscall('449 1 2')
        def test_mapping_bounds(self):
            maps = parse_maps('1000-2000 rw-p 00000000 00:00 0 [anon]\n2000-3000 r-xp 00001000 00:00 0 /native.so')
            self.assertEqual(address_info(maps, 0x2345)['file_offset'], '0x1345')
            self.assertIsNone(mapping_at(maps, 0x3000))
            self.assertIsNone(mapping_at(maps, 0x999))
            self.assertIs(address_info(maps, 0x2345), address_info(maps, 0x2345))
            with patch(__name__ + '.mapping_at', side_effect=AssertionError('Cached lookup scanned maps')):
                self.assertEqual(address_info(maps, 0x2345)['file_offset'], '0x1345')
        def test_vector_current_values_timeout_and_bounds(self):
            with tempfile.TemporaryFile() as file:
                file.truncate(0x5000)
                os.pwrite(file.fileno(), WAIT_STRUCT.pack(7, 0x2000, 2, 0) + WAIT_STRUCT.pack(9, 0x2004, 2, 0), 0x1000)
                os.pwrite(file.fileno(), struct.pack('<II', 7, 10), 0x2000)
                os.pwrite(file.fileno(), struct.pack('<qq', 20, 50), 0x3000)
                maps = parse_maps('1000-5000 rw-p 00000000 00:00 0 [synthetic]')
                call = {'args': [0x1000, 2, 0, 0x3000, 1, 0]}
                result = wait_vector(file.fileno(), maps, call, 123)
                self.assertEqual([e['equal_expected_at_read'] for e in result['entries']], [True, False])
                self.assertEqual(result['absolute_timeout'], {'seconds': 20, 'nanoseconds': 50})
                for count in (0, 129):
                    with self.assertRaises(ValueError): wait_vector(file.fileno(), maps, {'args': [0x1000, count, 0, 0, 1]}, 0)
                with self.assertRaises(ValueError): read_memory(file.fileno(), maps, 0x4fff, 4)
        def test_delta(self):
            before = {'start_ticks': 1, 'scheduler_runtime_ns': 10, 'scheduler_delay_ns': 20}
            after = dict(before, scheduler_runtime_ns=110, scheduler_delay_ns=40)
            delta = task_delta(before, after, 1000)
            self.assertEqual(delta['cpu_percent_one_core'], 10)
            self.assertEqual(delta['scheduler_delay_percent_wall'], 2)
        def test_wait_vector_unknown_size_does_not_read_eight_bytes(self):
            with tempfile.TemporaryFile() as file:
                file.truncate(0x2000)
                os.pwrite(file.fileno(), WAIT_STRUCT.pack(7, 0x1fff, 0, 0), 0x1000)
                maps = parse_maps('1000-2000 rw-p 0 00:00 0 [anonymous]')
                result = wait_vector(file.fileno(), maps, {'args': [0x1000, 1, 0, 0, 1]}, 1)
                self.assertIsNone(result['entries'][0]['value_size'])
                self.assertIn('Unsupported', result['entries'][0]['value_read_error'])
        def test_prefix_guard_only_returns_selected_value(self):
            content = b'UNRELATED=secret\0WINEPREFIX=' + PREFIX.encode() + b'\0AFTER=not-read\0'
            with patch('builtins.open', return_value=io.BytesIO(content)):
                self.assertEqual(private_prefix(123), PREFIX)
            with patch('builtins.open', return_value=io.BytesIO(b'WINEPREFIX=/other\0')):
                with self.assertRaises(RuntimeError): private_prefix(123)
        def test_vector_identity_ignores_deadline_and_current_values(self):
            import copy
            first = {'vector_address': {'address': '0x1000'}, 'count': 1,
                     'syscall_flags': 0, 'clock_id': 1,
                     'timeout_address': {'address': '0x3000'},
                     'snapshot_monotonic_ns': 100, 'absolute_timeout': {'seconds': 2, 'nanoseconds': 0},
                     'timeout_remaining_ns_at_read': 10,
                     'entries': [{'expected_value': 0, 'uaddr': {'address': '0x2000'},
                                  'flags': 2, 'reserved': 0, 'current_value': 0,
                                  'equal_expected_at_read': True}]}
            next_value = copy.deepcopy(first)
            next_value.update(snapshot_monotonic_ns=200, timeout_remaining_ns_at_read=20,
                              absolute_timeout={'seconds': 3, 'nanoseconds': 0})
            next_value['entries'][0].update(current_value=1, equal_expected_at_read=False)
            self.assertEqual(vector_key(first), vector_key(next_value))
            aggregate_vector(first, first)
            aggregate_vector(first, next_value)
            self.assertEqual(first['observations'], 2)
            self.assertEqual(first['timeout_remaining_ns_min'], 10)
            self.assertEqual(first['timeout_remaining_ns_max'], 20)
            self.assertEqual(first['entries'][0]['current_value_min'], 0)
            self.assertEqual(first['entries'][0]['current_value_max'], 1)
            self.assertEqual(first['entries'][0]['equal_expected_observations'], 1)
            next_value['entries'][0]['expected_value'] = 1
            self.assertNotEqual(vector_key(first), vector_key(next_value))
        def test_intermediate_guard_never_scans_processes(self):
            with patch(__name__ + '.discover_game', side_effect=AssertionError('Unexpected process scan')), \
                 patch(__name__ + '.stat', return_value={'start_ticks': 123}), \
                 patch(__name__ + '.private_prefix', return_value=PREFIX):
                guard(42, 123, PREFIX, check_unique=False)
            with patch(__name__ + '.stat', return_value={'start_ticks': 124}):
                with self.assertRaises(RuntimeError): guard(42, 123, PREFIX, check_unique=False)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(Tests)
    if not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful():
        raise SystemExit(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pid', type=int)
    parser.add_argument('--expect-start', type=int)
    parser.add_argument('--seconds', type=float, default=5)
    parser.add_argument('--hz', type=int, default=50)
    parser.add_argument('--threads', type=int, default=1, help='main plus busiest during initial150ms; max8')
    parser.add_argument('--tid', type=int, action='append', default=[], help='additional explicit task of the guarded process')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if not 0.5 <= args.seconds <= 10 or not 1 <= args.hz <= 100 or not 1 <= args.threads <= 8:
        parser.error('Bounds: seconds0.5..10, hz1..100, threads1..8')
    if args.output is None:
        parser.error('--output is required')
    report = sample(args)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({'pid': report['pid'], 'elapsed_seconds': report['elapsed_ns'] / 1e9,
                      'samples': len(report['samples']), 'wait_vectors': len(report['wait_vectors']),
                      'final_guard_passed': report['final_guard_passed'], 'output': str(args.output)}))
    if report.get('abort_error') or not report['final_guard_passed']:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
