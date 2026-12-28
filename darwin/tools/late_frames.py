#!/usr/bin/env python3
"""late_frames.py FRAMES WORK [FROM TO]: which of the window server's frames were late on the panel, and what made them so.

FRAMES and WORK are what `sysctl -b kern.hakios.fb_times_frames` and `..._work` gave (board/frame_times.h), after
`sysctl kern.hakios.fb_times=1`. FROM, TO: only the frames handed to the display between these two times
(mach_absolute_time).

A frame is late when the display took up two or more pictures between the one before it and it: a refresh showed the old
picture again. The one right at the edge, told not a millisecond too late, is an "edge" frame. (Not when more than PAUSE ms went by: nothing moved.) The reason is found by asking what would have had
it there in time. Its steps, each counted from the one before:
  start    from when it was due to begin, a refresh after the frame before began, to its SwapBegin
  cpu      from there until its last GPU work was given and it was handed over
  others   of its GPU work's wait, the time the GPU worked for other programs
  own      ... and the time it worked for the window server (this frame's work and the frame's before)
  after    from the GPU done until the display was told
A frame late by M (how long after its refresh began it was told) is put down to the step whose excess over that step's
median in the frames in time is the largest; "saves" says for how many late frames taking a step's excess, or all of the
others' work, away would have been enough."""
import statistics as st, struct, sys

TICKS = 24000.0                 # mach_absolute_time() a millisecond
GPU = 19200.0                   # the GPU's counter a millisecond
PAUSE = 40.0
TICK = 3335                     # the line at which INTF_FRAME_COUNT ticks; a new picture is taken at 2415, where the lines begin
FRAME = struct.Struct('<8I8Q')
WORK = struct.Struct('<2I5Q16s')


def frames_of(path):
    d = open(path, 'rb').read()
    out = []
    for i in range(0, len(d) // FRAME.size * FRAME.size, FRAME.size):
        v = FRAME.unpack_from(d, i)
        f = dict(id=v[0], refresh=v[1], line=v[2], layers=v[3], drawn=v[4:8], due=v[8], told=v[9], begun=v[10], came=v[11],
                 taken=v[12], ready=v[13], flipped=v[14], wanted=v[15])
        if f['id'] and f['begun'] and f['came'] and f['flipped']:
            f['refresh'] += f['line'] < TICK        # (the refresh it was told in, from one picture taken to the next)
            out.append(f)
    return sorted(out, key=lambda f: f['flipped'])


def work_of(path):
    d = open(path, 'rb').read()
    out = {}
    for i in range(0, len(d) // WORK.size * WORK.size, WORK.size):
        v = WORK.unpack_from(d, i)
        w = dict(fence=v[0], khz=v[1], entered=v[2], given=v[3], ggiven=v[4], begin=v[5], end=v[6],
                 name=v[7].split(b'\0')[0].decode('latin1'))
        if w['fence'] and w['end'] > w['begin'] > 0:
            out[w['fence']] = w
    return out


def main():
    frames, work = frames_of(sys.argv[1]), work_of(sys.argv[2])
    if len(sys.argv) > 4:
        frames = [f for f in frames if int(sys.argv[3]) <= f['flipped'] <= int(sys.argv[4])]
    # the GPU's counter against the processors', which starts anew with its power: by what was given around it, the closest
    # pair of the 16 before and after
    marks = sorted((w['fence'], w['given'] / TICKS - w['ggiven'] / GPU) for w in work.values() if w['given'] and w['ggiven'])
    if not marks or len(frames) < 3:
        sys.exit('late_frames.py: nothing to go by (%d frames, %d submissions)' % (len(frames), len(work)))
    at = {m[0]: i for i, m in enumerate(marks)}
    for w in list(work.values()):
        i = at.get(w['fence'])
        if i is None:
            continue
        near = [m[1] for m in marks[max(0, i - 16):i + 17] if abs(m[1] - marks[i][1]) < 0.5]
        w['g0'], w['g1'], w['g2'] = (w[k] / GPU + min(near) for k in ('ggiven', 'begin', 'end'))
    work = {k: w for k, w in work.items() if 'g0' in w}
    own = sorted(w['fence'] for w in work.values() if w['name'] == 'backboardd')
    for f in frames:
        fence = max((d for d in f['drawn'] if d in work and work[d]['name'] == 'backboardd'), default=0)
        f['fence'] = fence
    rows = []
    for a, b in zip(frames, frames[1:]):
        if not b['fence'] or not a['fence'] or b['id'] - a['id'] > 2:
            continue
        gap = (b['flipped'] - a['flipped']) / TICKS
        if gap > PAUSE or b['refresh'] < a['refresh']:
            continue
        jobs = [work[x] for x in own if a['fence'] < x <= b['fence']]
        if not jobs:
            continue
        begun, came = b['begun'] / TICKS, b['came'] / TICKS
        given = min(w['g0'] for w in jobs)
        last = max(w['g0'] for w in jobs)
        end = max(w['g2'] for w in jobs)
        other = {}
        for w in work.values():                 # other programs' work on the GPU between the frame's first work given and its last done
            if w['name'] in ('backboardd', 'kernel'):
                continue
            s, e = max(w['g1'], given), min(w['g2'], end)
            if e > s:
                other[w['name']] = other.get(w['name'], 0) + e - s
        others = sum(other.values())
        rows.append(dict(id=b['id'], gap=gap, missed=b['refresh'] - a['refresh'] - 1, before=a['line'], start=begun - a['begun'] / TICKS,
                         cpu=max(last, came) - begun, others=others, own=max(0, end - max(last, came)) if end > max(last, came) else 0,
                         gpu=sum(w['end'] - w['begin'] for w in jobs) / GPU, jobs=len(jobs), tail=end - max(last, came),
                         after=b['flipped'] / TICKS - max(end, came), khz=max(w['khz'] for w in jobs) / 1000,
                         held=sum(w['given'] - w['entered'] for w in jobs) / TICKS, other=other, line=b['line'],
                         told=b['told'] / TICKS - b['due'] / TICKS, sync=begun - b['due'] / TICKS, at=b['flipped'] / TICKS))
    ok, late = [r for r in rows if r['missed'] <= 0], [r for r in rows if r['missed'] > 0]
    print('%d frames looked at, %d late (%.1f %%), %d refreshes missed; %d shown over within a refresh' % (len(rows), len(late),
          100 * len(late) / max(1, len(rows)), sum(r['missed'] for r in late), sum(r['missed'] < 0 for r in rows)))
    if not ok or not late:
        return
    names = ('gap', 'start', 'sync', 'told', 'cpu', 'held', 'gpu', 'tail', 'others', 'after')
    print('%-9s %8s %8s | %8s %8s %8s   (ms)' % ('', 'in time', '90 %', 'late', '10 %', '90 %'))
    p = lambda xs, q: sorted(xs)[min(len(xs) - 1, int(q * len(xs)))]
    for n in names:
        x, y = [r[n] for r in ok], [r[n] for r in late]
        print('%-9s %8.2f %8.2f | %8.2f %8.2f %8.2f' % (n, st.median(x), p(x, .9), st.median(y), p(y, .1), p(y, .9)))
    waits = [r for r in late if r['start'] > 12 and r['start'] - r['gap'] > -4]
    print('of the late: %d begun a refresh or more after the frame before (%d of them within 1.2 ms of a whole number of refreshes), %d told '
          'under a millisecond after the edge' % (len(waits), sum(abs(r['start'] / 8.334 - round(r['start'] / 8.334)) < 0.144 for r in waits),
          sum(r['line'] < 2705 and r['gap'] < 12 for r in late)))
    med = {n: st.median([r[n] for r in ok]) for n in names}
    why, saved = {}, {}
    for r in late:
        over = {'start': r['start'] - med['start'], 'cpu': r['cpu'] - med['cpu'], 'others': r['others'] - med['others'],
                'own': r['tail'] - r['others'] - (med['tail'] - med['others']), 'after': r['after'] - med['after']}
        r['why'] = max(over, key=over.get)
        why[r['why']] = why.get(r['why'], 0) + 1
    print('largest excess:', ', '.join('%s %d' % x for x in sorted(why.items(), key=lambda x: -x[1])))
    who = {}
    for r in late:
        for n, ms in r['other'].items():
            who[n] = who.get(n, 0) + ms
    print('others, in late frames:', ', '.join('%s %.1f ms' % x for x in sorted(who.items(), key=lambda x: -x[1])[:6]) or 'none')
    for r in late[:int(sys.argv[5]) if len(sys.argv) > 5 else 40]:
        print('  %u gap %.1f missed %d: start %.1f (sync %.1f) cpu %.1f (held %.1f) tail %.1f others %.1f gpu %.1f in %d at %d MHz, after %.1f, line %d after %d: %s'
              % (r['id'], r['gap'], r['missed'], r['start'], r['sync'], r['cpu'], r['held'], r['tail'], r['others'], r['gpu'], r['jobs'],
                 r['khz'], r['after'], r['line'], r['before'], r['why']))


main()
