"""Aggregate sampled guest self times for a chosen interval of a 0.1.29–0.1.32 log."""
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


def sessions(lines):
    """Split before filtering frames. An aborted startup can follow a good run."""
    runs = []
    current = []
    for line in lines:
        if line.startswith('=== FreakOut session '):
            if current:
                runs.append(current)
            current = []
            continue
        if line.strip():
            current.append(line)
    if current:
        runs.append(current)
    return runs


def select_session(runs, number, start, end):
    if number is not None:
        if not 1 <= number <= len(runs):
            raise ValueError(f'no session {number} in {len(runs)} runs')
        return number, runs[number - 1]
    for i in reversed(range(len(runs))):
        for line in runs[i]:
            match = HOT.fullmatch(line.strip())
            if match and start <= int(match[1]) <= end and all(
                    ENTRY.fullmatch(item) for item in match[2].split()):
                return i + 1, runs[i]
    raise ValueError('no detailed guest samples in this interval, inspect --list-sessions')


def describe(number, run):
    frames = [int(m[1]) for line in run if (m := WORK.fullmatch(line.strip()))]
    stop = next((line.strip() for line in reversed(run)
                 if line.startswith(('Stopped at Present', 'Allocation failed'))), '')
    print(f'Session {number}, last Work #{max(frames, default=0)}, '
          f'{sum(l.startswith("HotX86 #") for l in run)} detailed samples', stop)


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
    parser.add_argument('--session', type=int, help='1-based session index (default: last matching profile)')
    parser.add_argument('--list-sessions', action='store_true')
    args = parser.parse_args()
    with args.log.open(errors='replace') as source:
        try:
            runs = sessions(source)
            if args.list_sessions:
                for i, run in enumerate(runs, 1):
                    describe(i, run)
            else:
                number, run = select_session(runs, args.session, args.start, args.end)
                if len(runs) > 1:
                    print(f'Using session {number} of {len(runs)}')
                summarize(run, args.start, args.end)
        except ValueError as exc:
            parser.error(str(exc))
