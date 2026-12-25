#!/usr/bin/env python3
"""AC-062. Compare packet-aligned receiver intervals with an optional, verified
numeric export of macOS thread activity. Never start a system trace here.
"""
import argparse
import bisect
import csv
import json
from collections import Counter, defaultdict

import pair_traces as packets

NS = 1_000_000_000
IDENTITY = ("trace_session", "receiver_pid", "receiver_tid", "stream")
EXTRA = IDENTITY[:3] + ("body_start_ns", "body_max_start_ns", "body_max_end_ns")
COLUMNS = IDENTITY + ("start_ns", "end_ns", "state", "error_ns", "lost")
STATES = ("unknown", "running", "runnable", "blocked")


class Timeline:
    """Half-open intervals in the receiver's clock. Reject ambiguous evidence."""

    def __init__(self, path=None):
        self.traces = {}
        self.supplied = path is not None
        if path is None:
            return
        tracks = defaultdict(list)
        with open(path, encoding="utf-8-sig", newline="") as file:
            reader = csv.reader(file, delimiter="\t")
            if next(reader, []) != list(COLUMNS):
                raise ValueError("invalid thread activity columns")
            for line in reader:
                if len(line) != len(COLUMNS):
                    raise ValueError("incomplete thread activity row")
                session, pid, tid, stream, start, end, state, error, lost = map(int, line)
                key = session, pid, tid, stream
                if min(key) <= 0 or not 0 <= start < end or state not in range(4) or min(error, lost) < 0:
                    raise ValueError("invalid thread identity, interval or state")
                tracks[key].append((start, end, state, error, lost))
        for key, events in tracks.items():
            events.sort()
            if any(a[1] > b[0] for a, b in zip(events, events[1:])):
                raise ValueError("overlapping thread states")
            self.traces[key] = [e[1] for e in events], events

    def measure(self, key, start, end):
        if not all(key):
            return None, "missing_identity"
        if not self.supplied:
            return None, "no_system_trace"
        if key not in self.traces:
            return None, "unmatched_identity"
        ends, events = self.traces[key]
        times = Counter()
        cursor = start
        for i in range(bisect.bisect_right(ends, start), len(events)):
            left, right, state, error, lost = events[i]
            if left > cursor:
                break
            if lost or not state:
                return None, "lost_or_unknown_state"
            if error > 1_000_000:
                return None, "clock_uncertainty"
            times[STATES[state]] += min(right, end) - cursor
            cursor = min(right, end)
            if cursor == end:
                return times, None
        return None, "incomplete_coverage"


def intervals(row, timeline):
    start, end = row["body_start_ns"], row["body_end_ns"]
    left, right = row["body_max_start_ns"], row["body_max_end_ns"]
    key = tuple(row[c] for c in IDENTITY)
    if None in (start, end) or start >= end or end - start != row["body_ns"]:
        return ((None, "invalid_or_missing_body"),) * 2
    body = timeline.measure(key, start, end)
    if (None in (left, right) or not row["body_max_call"] or
            not start <= left < right <= end or right - left != row["body_max_ns"]):
        return body, (None, "invalid_or_missing_call")
    return body, timeline.measure(key, left, right)


def summary(records):
    valid = [value for value, reason in records if not reason]
    return {"verified": len(valid), "unknown": len(records) - len(valid),
            "unknown_reasons": Counter(reason for _, reason in records if reason),
            "unknown_fraction": (len(records) - len(valid)) / len(records) if records else None,
            "time_ns": {s: sum(t[s] for t in valid) for s in STATES[1:]} if valid else None,
            "runnable_ms": packets.summarize([t["runnable"] for t in valid], True)}


def compare(pairs, timeline, fps):
    """Match sequence gaps to complete Windows tick intervals inside a write.
    Independently compare the last video before every gap to gap-free videos.
    """
    videos = [i for i, (w, _) in enumerate(pairs) if w["kind"] in packets.VIDEO_KINDS]
    if len(videos) < 2:
        return {"excluded": "too_few_videos"}
    w0, m0 = pairs[videos[0]]
    origin = w0["timestamp"] - w0["sequence"] * NS // fps
    if origin < 0 or any(w["timestamp"] - w["sequence"] * NS // fps != origin
                         for w, _ in (pairs[i] for i in videos)):
        return {"excluded": "fps_or_timestamp_mismatch"}
    if any((pairs[i][0]["kind"], pairs[i][0]["body_bytes"]) !=
           (w0["kind"], w0["body_bytes"]) for i in videos):
        return {"excluded": "mixed_video_format"}
    if any((m["split"], *(m[k] for k in IDENTITY)) !=
           (m0["split"], *(m0[k] for k in IDENTITY)) for _, m in pairs):
        return {"excluded": "mixed_receiver_identity_or_mode"}
    # AC-067. A rejected request is not a normal or raised comparison arm.
    qos = {(m.get("qos_requested"), m.get("qos_state")) for _, m in pairs}
    if len(qos) != 1:
        return {"excluded": "mixed_receiver_qos"}
    requested, state = qos.pop()
    if packets.qos_arm(m0) == "unconfirmed":
        return {"excluded": "receiver_qos_not_confirmed", "qos_requested": requested, "qos_state": state}
    # Both sides process media packets serially. Compare each clock only
    # with its own history, even across missing intermediate timestamps.
    last_body_end = last_write_end = missing_writes = 0
    for w, m in pairs:
        start, end = m["body_start_ns"], m["body_end_ns"]
        if start is not None and start < last_body_end:
            return {"excluded": "overlapping_receiver_bodies"}
        if end is not None:
            if end < last_body_end or (start is not None and start > end):
                return {"excluded": "reversed_receiver_time"}
            last_body_end = end
        elif start is not None:
            last_body_end = start
        duration = packets.write_ns(w)
        if w["start_ns"] is None or duration is None:
            missing_writes += 1
        if w["start_ns"] is not None:
            if w["start_ns"] < last_write_end:
                return {"excluded": "overlapping_sender_writes"}
            last_write_end = w["start_ns"] + (duration or 0)
    groups = {"before_gap": [], "before_normal": []}
    gaps = []
    writes = []
    skipped = covered = 0
    # Tick time and wire order are different. A blocking audio write can
    # cover the tick before an already prepared video is sent.
    bounds = []
    for i, j in zip(videos, videos[1:]):
        w, m = pairs[i]
        following = pairs[j][0]
        first, last = w["sequence"] + 1, following["sequence"]
        if last < first:
            return {"excluded": "non_increasing_sequence"}
        groups["before_gap" if first < last else "before_normal"].append(m)
        if first == last:
            continue
        skipped += last - first
        gaps.append({"previous_mac_ordinal": m["ordinal"], "first_tick": first, "ticks": last - first})
        bounds.append((first, last))
    # Convert each Windows write to a half-open range of whole ticks.
    # Intersect with the sequence gaps without expanding a large jump.
    gap_ends = [b for _, b in bounds]
    last_covered = -1
    prior_video = None
    groups.update(before_covering_write=[], before_other_write=[])
    for write, receiver in pairs:
        duration = packets.write_ns(write)
        if write["start_ns"] is not None and duration is not None:
            start = write["start_ns"] - origin
            low = (start - 1) * fps // NS + 1
            high = (start + duration) * fps // NS
            count = 0
            for idx in range(bisect.bisect_right(gap_ends, low), len(bounds)):
                first, last = bounds[idx]
                if first >= high:
                    break
                lo, hi = max(first, low), min(last, high)
                if hi <= lo:
                    continue
                if lo < last_covered:
                    return {"excluded": "overlapping_writes"}
                last_covered = hi
                count += hi - lo
            if count:
                covered += count
                writes.append({"win_ordinal": write["ordinal"], "mac_ordinal": receiver["ordinal"],
                               "prior_video": prior_video["ordinal"] if prior_video else None,
                               "ticks": count})
            if prior_video:
                groups["before_covering_write" if count else "before_other_write"].append(prior_video)
        # Only the immediately preceding packet qualifies for this comparison.
        prior_video = receiver if write["kind"] in packets.VIDEO_KINDS else None
    result = {"win_stream": w0["stream"], "mac_stream": m0["stream"], "split": m0["split"],
              "qos_requested": requested, "qos_state": state, "large_buffers": m0.get("large_buffers"),
              "first_video_ordinal": w0["ordinal"], "fps": fps, "kind": w0["kind"],
              "body_bytes": w0["body_bytes"], "skipped_ticks": skipped,
              "missing_write_timings": missing_writes,
              "ticks_not_confirmed_in_writes": None if missing_writes else skipped - covered,
              "gaps": gaps,
              "writes_covering_ticks": writes}
    for name, rows in groups.items():
        measured = [intervals(m, timeline) for m in rows]
        result[name] = {"videos": len(rows),
                        "body": summary([p[0] for p in measured]),
                        "longest_call": summary([p[1] for p in measured])}
        for field in ("body_ns", "body_max_ns"):
            times = [r[field] for r in rows if r[field] is not None]
            result[name][field] = {"known": len(times),
                                   "over_one_frame": sum(t * fps > NS for t in times),
                                   "at_least_50ms": sum(t >= 50_000_000 for t in times)}
    return result


def analyze(windows, mac, fps, states=None, window=None):
    timeline = Timeline(states)
    w, wk, wi, ww = packets.load(windows, "windows", packets.WIN, ("start_ns",))
    m, mk, mi, mw = packets.load(mac, "mac", packets.MAC,
                                 packets.MAC_OPTIONAL + packets.MAC_VIDEO + EXTRA)
    if window:
        stream, first, last = window
        w = [r for r in w if r["stream"] == stream and first <= r["ordinal"] <= last]
    runs, rejected = packets.pair(w, wk, m, mk)
    return {"warnings": ww + mw, "windows": wi, "mac": mi, "selected_packets": len(w),
            "paired_packets": sum(len(r["pairs"]) for r in runs), "rejected": rejected,
            "comparisons": [compare(r["pairs"], timeline, fps) for r in runs]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("windows")
    parser.add_argument("mac")
    parser.add_argument("--fps", required=True, type=int)
    parser.add_argument("--window", nargs=3, type=int, metavar=("WIN_STREAM", "FIRST", "LAST"))
    parser.add_argument("--states", help="verified, normalized thread intervals TSV")
    args = parser.parse_args()
    if not 1 <= args.fps <= 240 or (args.window and
            (min(args.window) < 1 or args.window[1] > args.window[2])):
        parser.error("invalid fps or packet window")
    try:
        print(json.dumps(analyze(args.windows, args.mac, args.fps, args.states, args.window), indent=2))
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))
