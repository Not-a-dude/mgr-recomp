#!/usr/bin/env python3
"""Compare complete balanced clear-policy blocks from real Present intervals.

Scene bounds must be selected from inspected images/runtime evidence, not FPS.
No slow samples are removed. No tracing data or generated game assets required.
"""
import argparse
import json
import math
from pathlib import Path
import statistics


def percentile(values, fraction):
    values = sorted(values)
    index = (len(values) - 1) * fraction
    lo = math.floor(index)
    hi = math.ceil(index)
    return values[lo] + (values[hi] - values[lo]) * (index - lo)


def analyze(rows, first, last, min_draws):
    blocks = {}
    seen = set()
    for row in rows:
        frame = row['frame_id']
        if frame in seen:
            raise ValueError(f'Duplicate frame {frame}; do not concatenate runs')
        seen.add(frame)
        # Runtime frames are ZERO-based; choose_clear_policy uses frames / 4.
        blocks.setdefault(frame // 4, []).append(row)
    modes = {True: [], False: []}
    paired = []
    accepted = []
    for block, group in sorted(blocks.items()):
        if {r['frame_id'] for r in group} != set(range(block * 4, block * 4 + 4)):
            continue
        if any(r['frame_id'] < first or r['frame_id'] > last for r in group):
            continue
        if any(r['source_width'] != 1600 or r['source_height'] != 720 or
               r['draws_since_lastPresent'] < min_draws for r in group):
            continue
        if any(r['interval_ms'] is None for r in group):
            continue
        if any(not math.isfinite(r['interval_ms']) or r['interval_ms'] <= 0
               for r in group):
            raise ValueError('Invalid interval in selected block')
        if any(type(r['clear_merge_bool']) is not bool for r in group):
            raise ValueError('Policy must be a JSON boolean')
        if sum(r['clear_merge_bool'] for r in group) != 2:
            raise ValueError(f'Unbalanced block {block}; wrong mode or run')
        delta = []
        for mode in (True, False):
            values = [r['interval_ms'] for r in group
                      if r['clear_merge_bool'] == mode]
            modes[mode].extend(values)
            delta.append(statistics.mean(values))
        paired.append(delta[0] - delta[1])
        accepted.extend(group)
    if not accepted:
        raise ValueError('No complete scene-qualified balanced blocks')
    result = {
        'zero_based_frame_ids': True,
        'first_frame': min(r['frame_id'] for r in accepted),
        'last_frame': max(r['frame_id'] for r in accepted),
        'blocks': len(paired), 'frames': len(accepted),
        'source': [1600, 720], 'min_draws_filter': min_draws,
        'draws_range': [min(r['draws_since_lastPresent'] for r in accepted),
                        max(r['draws_since_lastPresent'] for r in accepted)],
        'slow_intervals_excluded': False,
    }
    for mode, name in ((True, 'merge'), (False, 'legacy')):
        values = modes[mode]
        result[name] = {
            'frames': len(values), 'elapsed_ms': sum(values),
            'fps': 1000 * len(values) / sum(values),
            'mean_ms': statistics.mean(values),
            'median_ms': statistics.median(values),
            'p95_ms': percentile(values, .95), 'max_ms': max(values),
        }
    mean_delta = statistics.mean(paired)
    se = statistics.stdev(paired) / math.sqrt(len(paired)) if len(paired) > 1 else None
    result['paired_merge_minus_legacy_ms'] = {
        'mean': mean_delta, 'median': statistics.median(paired),
        'standard_error': se,
        'approx_normal_95_interval': None if se is None else
        [mean_delta - 1.96 * se, mean_delta + 1.96 * se],
        'limitation': 'Within-run paired estimate; temporal correlation and GPU state carryover remain possible',
    }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path)
    parser.add_argument('--first-frame', type=int, required=True)
    parser.add_argument('--last-frame', type=int, required=True)
    parser.add_argument('--min-draws', type=int, required=True)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    rows = [json.loads(line) for line in args.input.read_text().splitlines() if line.strip()]
    result = analyze(rows, args.first_frame, args.last_frame, args.min_draws)
    encoded = json.dumps(result, indent=2) + '\n'
    if args.output:
        args.output.write_text(encoded)
    print(encoded, end='')


if __name__ == '__main__':
    main()
