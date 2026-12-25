#!/usr/bin/env python3
"""Show one five-lane 6 -> 4 idle gap per FIFO picture and nearby release events.

The closest publication is a candidate. Use --ea to follow the same destination
across runs. Neither proximity nor a condition-variable wake establishes cause.
"""
import argparse
from bisect import bisect_right
from statistics import median


def events(path, kinds):
    with open(path) as stream:
        for row in stream:
            if row.startswith("# ps3_ftrace ") and " dropped=0 " not in row:
                raise SystemExit("Incomplete trace. Increase PS3_FTRACE_CAP or shorten the window.")
            if not row[0].isdigit():
                continue
            k, who, a, b, t, end = row.split()
            if int(k) in kinds:
                yield int(k), int(who), int(a, 16), int(b, 16), float(t), float(end)


def picture_gaps(path, min_us):
    flips, drains, busy = [], [], []
    for k, lane, _, wid, t, end in events(path, {4, 7, 8}):
        if k == 8:
            flips.append(t)
        elif k == 7:
            drains.append((t, end))
        elif lane < 5:
            busy.append((t, end, lane, wid))
    flips.sort()
    drains.sort()
    best = {}
    last = None
    for t, end, lane, wid in sorted(busy):
        if last and last[3] == 6 and wid == 4 and t - last[1] >= min_us:
            pic = bisect_right(flips, t)
            if 0 < pic < len(flips) and last[1] >= flips[pic - 1]:
                gap = t - last[1]
                if pic not in best or gap > best[pic]["gap"]:
                    best[pic] = dict(pic=pic, gap=gap, six=last[1], four=t, lane=lane)
        if not last or end > last[1]:
            last = (t, end, lane, wid)
    for g in best.values():
        i = bisect_right(drains, (g["four"], float("inf"))) - 1
        if i >= 0 and drains[i][1] >= g["four"]:
            g["lead"] = drains[i][1] - g["four"]
    return list(best.values()), len(flips) - 1


def annotate(path, gaps, ea):
    # Keep only outstanding releases, one coordinator instance and events
    # inside the selected gaps. A busy capture can contain millions of writes.
    starts = [g["six"] for g in gaps]
    active, coord = {}, {}
    for k, who, a, b, t, _ in events(path, range(18, 26)):
        if k == 18:
            active[who] = dict(serial=who, ea=a, value=b, seen=t)
        elif k == 19 and who in active:
            active[who].update(held=t, method=a)
        elif k == 20 and who in active:
            active[who].update(publish=t, reason=a)
            if not active[who]["ea"]:  # local report has no guest line
                del active[who]
        elif k == 23 and who == 0:
            coord[a] = (t, b)
        elif k in (21, 22, 24, 25):
            release = active.pop(who, None) if k == 21 else None
            i = bisect_right(starts, t) - 1
            if i < 0 or t > gaps[i]["four"]:
                continue
            g = gaps[i]
            if release and (ea is None or release["ea"] == ea):
                g.update(release=release, line=t, line_ea=a, hook=b)
            if k == 22 and who == 0 and t >= g.get("request", 0):
                g.update(request=t, request_ea=a, source=b)
            if k in (24, 25) and who == g["lane"] and a == 4:
                if k == 24:
                    g.update(dispatch=t, dispatch_pass=b)
                elif t == g["four"]:
                    g.update(enter=t, enter_pass=b)
    for g in gaps:
        p = g.get("enter_pass")
        if p and p in coord:
            g["coord"], g["wait"] = coord[p]


REASONS = ("direct", "branch", "window", "order", "pass-end", "full", "copy-jump", "copy-put")
WAITS = ("kick", "wake", "timeout", "poll", "error")


def describe(g):
    parts = [f"pic={g['pic']} gap_us={g['gap']:.3f} end6={g['six']:.3f} start4={g['four']:.3f}"]
    if "lead" in g:
        parts.append(f"drain_left_us={g['lead']:.3f}")
    if "release" in g:
        r = g["release"]
        parts.append(f"candidate={r['serial']} ea={r['ea']:08x} value={r['value']:08x} seen={r['seen']:.3f}")
        if "held" in r:
            parts.append(f"held={r['held']:.3f} hold_us={r['publish'] - r['held']:.3f}")
        parts.append(f"publish={r['publish']:.3f} reason={REASONS[r['reason']]} "
                     f"line={g['line']:.3f} line_ea={g['line_ea']:08x} hook={g['hook']}")
    if "request" in g:
        parts.append(f"request={g['request']:.3f} request_ea={g['request_ea']:08x} source={g['source']}")
    if "coord" in g:
        parts.append(f"coord={g['coord']:.3f} wait={WAITS[g['wait']]}")
    if "dispatch" in g:
        parts.append(f"dispatch={g['dispatch']:.3f} pass={g['dispatch_pass']} lane={g['lane']}")
    if "enter" in g:
        parts.append(f"enter={g['enter']:.3f}")
    return " ".join(parts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("--min-us", type=int, default=1000, help="minimum idle gap (default 1000)")
    parser.add_argument("--ea", type=lambda s: int(s, 16), help="hex destination EA")
    args = parser.parse_args()
    if args.min_us < 0:
        parser.error("--min-us must be nonnegative")
    gaps, pictures = picture_gaps(args.trace, args.min_us)
    if pictures < 1:
        raise SystemExit("Need two FIFO flips for a complete picture.")
    annotate(args.trace, gaps, args.ea)
    for g in gaps:
        print(describe(g))
    leads = [g["lead"] for g in gaps if "lead" in g]
    total = sum(g["gap"] for g in gaps)
    print(f"pictures={pictures} gaps={len(gaps)} in_drain={len(leads)} ms_per_picture={total / pictures / 1000:.3f}")
    if gaps:
        print(f"median_gap_us={median(g['gap'] for g in gaps):.3f}")
    if leads:
        print(f"median_drain_left_us={median(leads):.3f}")


if __name__ == "__main__":
    main()
