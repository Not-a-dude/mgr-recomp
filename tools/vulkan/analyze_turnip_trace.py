#!/usr/bin/env python3
"""Summarize saved Turnip text traces; never connects to or runs the game.

Trace END OF FRAME numbers are driver flushes, not game Present frame IDs.
Durations are instrumented pass spans, not exclusive shader self time.
"""
import argparse
from collections import Counter
import heapq
import json
from pathlib import Path
import re


def fields(text):
    return dict(re.findall(r'(\w+)=([^,]*)(?:, |$)', text.strip()))


def analyze(path):
    modes, reasons, lrz, dimensions = Counter(), Counter(), Counter(), Counter()
    writes, statuses = Counter(), Counter()
    lrz_valid, large_modes = Counter(), Counter()
    top = []
    current = None
    unmatched = 0
    events = Counter()
    pass_index = 0
    with path.open(errors='replace') as source:
        for line_number, line in enumerate(source, 1):
            event = re.search(r'\b(start|end)_(render_pass|gmem_load|gmem_store|draw_ib_gmem|draw_ib_sysmem)\b', line)
            if event:
                events[event.group()] += 1
            if re.search(r'\bstart_render_pass ', line):
                if current is not None:
                    unmatched += 1
                current = fields(line.split('start_render_pass ', 1)[1])
                current.update(start_ns=int(line.split()[0]), start_line=line_number)
            elif re.search(r'\bend_render_pass ', line):
                end = fields(line.split('end_render_pass ', 1)[1])
                mode = end.get('tiledRender', 'unknown')
                modes[mode] += 1
                reasons[end.get('forceRenderModeReason', '') or '(autotuned)'] += 1
                lrz[end.get('lrzDisableReason', '') or '(no disable reason)'] += 1
                writes[end.get('lrzWriteDisableReason', '') or '(no disable reason)'] += 1
                statuses[end.get('lrzStatus', 'unknown')] += 1
                lrz_valid[end.get('lrz', 'unknown')] += 1
                if int(end.get('drawCount', '0')) >= 10:
                    large_modes[f"tiled={mode}:lrz={end.get('lrz', 'unknown')}"] += 1
                if current is None:
                    unmatched += 1
                else:
                    end_ns = int(line.split()[0])
                    row = dict(current, **end, index=pass_index, end_line=line_number,
                               span_ms=(end_ns-current['start_ns']) / 1e6)
                    dimensions[f"{current.get('width')}x{current.get('height')}:tiled={mode}"] += 1
                    # A bounded list keeps reports practical even for long logs.
                    heapq.heappush(top, (row['span_ms'], pass_index, row))
                    if len(top) > 30:
                        heapq.heappop(top)
                current = None
                pass_index += 1
    if current is not None:
        unmatched += 1
    return dict(source=str(path.resolve()), passes=pass_index,
                tiled_render_counts=dict(modes), force_reasons=dict(reasons),
                lrz_status=dict(statuses), lrz_disable_reasons=dict(lrz),
                driver_lrz_valid=dict(lrz_valid),
                passes_with_at_least_10_draws=dict(large_modes),
                lrz_write_disable_reasons=dict(writes), extents=dict(dimensions),
                trace_events=dict(events), unmatched_pass_markers=unmatched,
                largest_instrumented_pass_spans=[r for _, _, r in sorted(top, reverse=True)],
                limitations=['Instrumented pass spans are not acceptance FPS or shader self time.',
                             'Driver END OF FRAME identifiers are not game Present frame identifiers.',
                             'lrzStatus is a GPU direction-tracking value; it alone does not establish LRZ use on pre-A650.',
                             'GMEM event counts do not establish physical bus byte counts.'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    text = json.dumps(analyze(args.trace), indent=2) + '\n'
    if args.output:
        args.output.write_text(text)
    else:
        print(text, end='')


if __name__ == '__main__':
    main()
