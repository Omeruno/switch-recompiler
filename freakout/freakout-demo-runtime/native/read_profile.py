"""Aggregate sampled guest self times for a chosen interval of a 0.1.29 or 0.1.30 log."""
import argparse
from collections import Counter
from pathlib import Path
import re
from statistics import median

KNOWN = {0x574990: 'frame timer', 0x524f60: 'matrix to quaternion',
         0x644da0: 'skin deformation'}
HOT = re.compile(r'^HotX86 #(\d+) pc:self_us:calls (.+)$')
ENTRY = re.compile(r'^([0-9a-f]{8}):([0-9.]+):(\d+)$')
WORK = re.compile(r'^Work #(\d+) trace=(\d+) .* wall_ms=([0-9.]+)$')


def summarize(lines, start, end):
    times, calls, frames, wall = Counter(), Counter(), set(), {}
    for line in lines:
        work = WORK.fullmatch(line.strip())
        if work:
            wall[int(work[1])] = (int(work[2]), float(work[3]))
        hot = HOT.fullmatch(line.strip())
        if not hot or not start <= int(hot[1]) <= end:
            continue
        frame = int(hot[1])
        if frame in frames:
            raise ValueError(f'duplicate Present #{frame}, use one run per log')
        entries = [ENTRY.fullmatch(x) for x in hot[2].split()]
        if not entries or not all(entries):
            continue
        frames.add(frame)
        for match in entries:
            address = int(match[1], 16)
            times[address] += float(match[2])
            calls[address] += int(match[3])
    if not frames:
        raise ValueError('no detailed guest samples in this interval')
    pairs = [(wall[f-1][1], wall[f][1]) for f in frames if f - 1 in wall and f in wall
             and not wall[f-1][0] and wall[f][0] and f > start]
    print(f'{len(frames)} sampled frames, #{min(frames)}..#{max(frames)}')
    if pairs:
        print('Paired median wall ms (control, traced):',
              *(round(median(series), 2) for series in zip(*pairs)))
    print('Only entries in each frame’s top 24 are counted. Totals are lower bounds.')
    print('guest PC    summed self ms    calls in top samples    known role')
    for address, us in times.most_common(24):
        print(f'{address:08x} {us/1000:17.3f} {calls[address]:23d}    {KNOWN.get(address, "")}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--start', type=int, default=1)
    parser.add_argument('--end', type=int, default=2**32-1)
    args = parser.parse_args()
    with args.log.open(errors='replace') as source:
        try:
            summarize(source, args.start, args.end)
        except ValueError as exc:
            parser.error(str(exc))
