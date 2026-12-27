"""Compare WGC observations preceding fresh and repeated local writes (build 29)."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict, namedtuple
import csv
import json
from pathlib import Path


Frame = namedtuple("Frame", """
    row lost_before stream generation tick mode outcome skipped submitted_id pending_end
    tick_generation tick_state tick_notifications tick_dequeued tick_choice_id
    early_generation early_state early_dequeued collected_id sent_id pending_before retry_result
""")
Event = namedtuple("Event", """
    row lost_before stream generation tick kind callback_qpc_ns wait_generation watch
    wait_result early_reason regular_begin_qpc_ns regular_end_qpc_ns
""")


def load(path, record):
    rows = []
    footer = None
    broken = False
    with path.open(encoding="ascii", newline="") as file:
        reader = csv.reader(file, delimiter="\t")
        header = next(reader, [])
        columns = [header.index(name) for name in record._fields]
        for cells in reader:
            if footer is not None:
                broken = True
                break
            try:
                if cells[:1] == ["#end"] and len(cells) == 4:
                    footer = tuple(map(int, cells[1:]))
                elif len(cells) == len(header):
                    row = record(*(int(cells[i]) if cells[i] else None for i in columns))
                    broken |= row.row != len(rows) + 1 or row.lost_before != 0
                    rows.append(row)
                else:
                    broken = True
            except ValueError:
                broken = True
    status, written, lost = footer or (None, None, None)
    return rows, dict(rows=len(rows), bytes=path.stat().st_size, status=status, lost=lost,
                      complete=not broken and footer == (0, len(rows), 0))


def key(row):
    return row.stream, row.generation, row.tick


def follows(a, b):
    # Never bridge a skipped slot, intervening frame, switch or reconnect.
    return (a and b and a.row is not None and a.row + 1 == b.row and b.lost_before == 0
            and a.tick is not None and a.tick >= 0
            and a.tick + 1 == b.tick and key(a)[:2] == key(b)[:2]
            and (a.generation or 0) > 0 and (a.stream or 0) > 0)


def interval(times, begin, end):
    """An open interval. Ties with a boundary or another event are ambiguous."""
    if not 0 < begin < end:
        return None, None
    left, right = bisect_left(times, begin), bisect_right(times, end)
    if left == right:
        return 0, None
    if times[left] == begin or times[right-1] == end or any(
            times[i-1] == times[i] for i in range(left+1, right)):
        return None, None
    return right-left, times[left]-begin


def submission(f):
    if (f.tick_state != 1 or f.tick_generation != f.generation or (f.generation or 0) <= 0
            or f.submitted_id is None or f.submitted_id < 0 or f.pending_end is None or f.pending_end < 0):
        return "unknown"
    return "submit" if f.submitted_id else "no_submit"


def repeat_state(f):
    if f.retry_result == 1 and f.pending_before == 0:
        return "no_prior"
    if f.retry_result == 2 and (f.pending_before or 0) > 0:
        return "retry_busy"
    return "unknown"


def early(frame, event):
    if not event or event.wait_generation != frame.generation:
        return "unknown"
    if event.early_reason in (2, 3, 4, 5, 6):
        return "skipped"
    if event.early_reason == 7 and frame.early_generation == frame.generation:
        if frame.early_state == 2:
            return "failed"
        if frame.early_state == 1 and frame.early_dequeued is not None and frame.early_dequeued >= 0:
            return "dequeued" if frame.early_dequeued else "empty"
    return "unknown"


def observe(frames, events, complete):
    callbacks, ticks, ends, invalid = defaultdict(list), {}, {}, set()
    for e in events:
        if e.kind == 1:
            if (e.stream or 0) <= 0 or (e.generation or 0) <= 0:
                complete = False
            callbacks[key(e)[:2]].append(e.callback_qpc_ns or 0)
        elif e.kind == 2:
            ticks[key(e)] = e if key(e) not in ticks else None
        else:
            complete = False
    # Reject a clock reversal rather than counting the same callback twice.
    for f in frames:
        e = ticks.get(key(f))
        group = key(f)[:2]
        if e and e.regular_begin_qpc_ns and e.regular_end_qpc_ns:
            if e.regular_begin_qpc_ns < ends.get(group, 0):
                invalid.add(group)
            ends[group] = e.regular_end_qpc_ns
    for times in callbacks.values():
        times.sort()
    # File order across callback and sender threads need not be clock order.
    observations = []
    duplicates = Counter(map(key, frames))
    previous = None
    for i, f in enumerate(frames):
        e = ticks.get(key(f))
        times = callbacks[key(f)[:2]]
        obs = dict(before=None, during=None, after=None, first_gap_ns=None,
                   next_early="unknown", wait_generation=e.wait_generation if e else None,
                   watch=e.watch if e else None,
                   wait_result=e.wait_result if e else None, early_reason=e.early_reason if e else None)
        observations.append(obs)
        if (not complete or not e or duplicates[key(f)] != 1 or key(f)[:2] in invalid
                or f.tick_generation != f.generation or f.tick_state != 1
                or (f.generation or 0) <= 0 or (f.stream or 0) <= 0 or f.tick is None or f.tick < 0
                or f.tick_notifications is None or f.tick_notifications < 0 or (times and times[0] <= 0)
                or not 0 < (e.regular_begin_qpc_ns or 0) < (e.regular_end_qpc_ns or 0)):
            previous = None
            continue
        obs["during"], _ = interval(times, e.regular_begin_qpc_ns, e.regular_end_qpc_ns)
        if previous and follows(frames[i-1], f) and e.wait_generation == f.generation:
            prior = observations[i-1]
            count, gap = interval(times, previous.regular_end_qpc_ns, e.regular_begin_qpc_ns)
            prior.update(after=count, first_gap_ns=gap, next_early=early(f, e))
            obs["before"] = count
        previous = e
    return observations


def summarize(samples):
    result = {"ticks": len(samples)}
    for name in ("before", "during", "after"):
        counts = [s[name] for s in samples if s[name] is not None]
        result[name] = dict(callbacks=sum(counts), none=counts.count(0),
                            observed=sum(n > 0 for n in counts), unknown=len(samples)-len(counts))
    gaps = sorted(s["first_gap_ns"] for s in samples if s["first_gap_ns"] is not None)
    result["first_gap_ns"] = (dict(min=gaps[0], p50=gaps[(len(gaps)-1)//2], max=gaps[-1])
                              if gaps else None)
    result["next_early"] = Counter(s["next_early"] for s in samples)
    result["next_early_after_callback"] = Counter(s["next_early"] for s in samples if s["after"])
    return result


def analyze(path, stream=None, first_tick=None, last_tick=None, details=False):
    report = {}
    traced = path.name.endswith(".wgc.tsv")
    frames_path = path.with_suffix("").with_suffix(".frames.tsv") if traced else path
    rows, report["frames"] = load(frames_path, Frame)
    frames = [r for r in rows if r.mode == 2]
    samples = [None] * len(frames)
    if traced:
        events, report["wgc"] = load(path, Event)
        samples = observe(frames, events, report["frames"]["complete"] and report["wgc"]["complete"])
        count = sum(e.kind == 1 for e in events)
        placed = sum((s["during"] or 0) + (s["after"] or 0) for s in samples)
        report["wgc"].update(callbacks=count, unplaced_callbacks=count-placed)

    totals = Counter(fresh=0, repeat=0, other=0, skipped=0, no_submit=0,
                     unknown_submission=0, empty_to_fresh=0, empty_to_repeat=0)
    transitions, groups, selected, records = Counter(), defaultdict(list), [], []
    repeats = Counter(no_prior=0, retry_busy=0, unknown=0)
    streak = 0
    for i, (f, sample) in enumerate(zip(frames, samples)):
        prev = frames[i-1] if i and follows(frames[i-1], f) else None
        action = submission(f)
        streak = (streak if prev else 0) + 1 if action == "no_submit" else 0
        if ((stream is not None and stream != f.stream)
                or (first_tick is not None and (f.tick is None or f.tick < first_tick))
                or (last_tick is not None and (f.tick is None or f.tick > last_tick))):
            continue
        outcome = {1: "fresh", 2: "repeat"}.get(f.outcome, "other")
        totals[outcome] += 1
        totals["skipped"] += f.skipped or 0
        totals["no_submit"] += action == "no_submit"
        totals["unknown_submission"] += action == "unknown"
        retry = repeat_state(f) if outcome == "repeat" else None
        if retry:
            repeats[retry] += 1
        group = "unknown"
        if (report["frames"]["complete"] and prev and prev.outcome in (1, 2)
                and f.outcome in (1, 2) and submission(prev) != "unknown"):
            source = submission(prev)
            group = source + "_to_" + outcome
            if (not prev.submitted_id and not prev.pending_end and
                    prev.tick_dequeued == prev.tick_choice_id == 0):
                totals["empty_to_" + outcome] += 1
            if traced:
                groups[group].append(samples[i-1])
        transitions[group] += 1
        if traced:
            selected.append(sample)
        if details:
            records.append(dict(stream=f.stream, generation=f.generation, tick=f.tick,
                                submitted_id=f.submitted_id, pending_end=f.pending_end,
                                collected_id=f.collected_id, sent_id=f.sent_id, repeat_state=retry,
                                pending_before=f.pending_before, retry_result=f.retry_result,
                                outcome=outcome, no_submit_streak=streak,
                                transition=group, **(sample or {})))
    report.update(counts=totals, transitions=transitions, repeat_state=repeats)
    if traced:
        report.update(polls=summarize(selected),
                      preceding_polls={g: summarize(s) for g, s in groups.items()})
    if details:
        report["ticks"] = records
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path, help="run.wgc.tsv or run.frames.tsv (baseline)")
    parser.add_argument("--stream", type=int)
    parser.add_argument("--first-tick", type=int)
    parser.add_argument("--last-tick", type=int)
    parser.add_argument("--details", action="store_true", help="include individual selected ticks")
    args = parser.parse_args()
    if not args.path.name.endswith((".frames.tsv", ".wgc.tsv")):
        parser.error("expected .frames.tsv or .wgc.tsv")
    if args.stream is None and (args.first_tick is not None or args.last_tick is not None):
        parser.error("tick bounds require --stream")
    if ((args.first_tick or 0) < 0 or (args.last_tick is not None and args.last_tick < (args.first_tick or 0))):
        parser.error("invalid tick bounds")
    try:
        print(json.dumps(analyze(**vars(args)), indent=2))
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))
