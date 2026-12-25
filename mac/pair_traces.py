#!/usr/bin/env python3
"""Pair Windows sender / macOS receiver packet TSVs; print a JSON summary.

Usage: pair_traces.py WINDOWS.tsv MAC.tsv
Only compare durations. Match wire timestamps as integers.
read_gap_ns on a row is the gap AFTER that packet. Clocks are never compared.
"""
import json
import math
import sys
from collections import Counter, defaultdict

SLOW_NS = 16_670_000
VIDEO_KINDS = (1, 4)  # wire enum: Video, Packed
IDENT = ("stream", "ordinal", "media_end", "kind", "sequence", "timestamp", "body_bytes")
WIN = ("header_ns", "body_ns", "rwin_ms")
SNDBUF = ("sndbuf_requested_bytes", "sndbuf_effective_bytes", "sndbuf_state")
WIN_OPTIONAL = SNDBUF + ("sndbuf_bytes", "inflight_before", "inflight_after", "video_repeat")
LARGE_RCVBUF = 8 * 1024 * 1024  # requested by the Mac large buffer mode
MAC_SOCKET = ("rcvbuf_bytes", "unread_bytes")  # sampled about once per second
HIGH_WATER = ("high_video", "high_audio_frames", "high_bytes")
MAC = ("read_gap_ns", "obs_ns", "lock_wait_ns", "lock_hold_ns", "grow_ns",
       "convert_ns", "post_obs_ns", "header_recv_ns", "body_recv_ns")
MAC_DURATIONS = ("queue_wait_ns", "backpressure_ns", "body_max_ns",
                 "body_sample_recv_ns", "body_sample_cpu_ns", "saturated_wait_ns", "drain_wait_ns")
MAC_COUNTS = ("queued_video", "queued_audio_frames", "queued_bytes",
              # Cumulative for one recording and connection.
              "high_video", "high_audio_frames", "high_bytes", "saturated_packets", "drain_waits",
              "queue_depth", "body_max_call", "body_max_offset_bytes", "body_max_request_bytes",
              "body_sample_unread_before_bytes", "body_sample_unread_after_bytes")
MAC_FLAGS = ("split", "delivered", "large_buffers")
QOS = ("qos_requested", "qos_state")
MAC_OPTIONAL = MAC_DURATIONS + MAC_COUNTS + MAC_FLAGS + QOS + ("body_max_return_bytes", "body_sample_call")
# These probes belong to body_max_call, independent of the legacy first-call sample.
MAC_MAX_CALL = ("body_max_cpu_ns", "body_max_unread_before_bytes", "body_max_unread_after_bytes")
MAC_VIDEO = ("body_cpu_ns", "body_detail") + MAC_MAX_CALL + ("body_end_ns", "obs_start_ns", "body_calls", "body_ns")


def load(path, side, extra, optional=()):
    """Return (usable rows tagged with segment id, key counts, file info)."""
    header, footer, prev, segments = None, None, None, 0
    rows, keys, seen, breaks, warnings = [], Counter(), Counter(), Counter(), []
    with open(path, encoding="utf-8-sig") as handle:
        for line in handle:
            cells = line.rstrip("\r\n").split("\t")
            if cells[0] == "#end":
                if footer is not None:
                    sys.exit("multiple footers")
                footer = cells[1].strip() if len(cells) > 1 else ""
                continue
            if header is None:
                names = [c.strip().lstrip("# ") for c in cells]
                if "ordinal" in names:
                    if len(names) != len(set(names)):
                        sys.exit("duplicate columns")
                    header = names
                    missing = set(IDENT + extra + ("lost_before",)) - set(names)
                    if missing:
                        sys.exit(f"{path}: missing columns {sorted(missing)}")
                continue
            if not line.strip():
                continue
            seen["data_rows"] += 1
            if footer is not None:
                sys.exit("data after #end")
            raw = dict(zip(header, (c.strip() for c in cells)))
            try:
                if len(cells) != len(header):
                    raise ValueError("wrong field count")
                row = {c: int(raw[c]) for c in IDENT}
                row.update({c: int(raw[c]) if raw[c] else None for c in extra})
                row.update({c: int(raw[c]) if raw.get(c) else None for c in optional})
                lost = int(raw["lost_before"]) if raw["lost_before"] else None
                if (row["kind"] not in (1, 2, 4) or not row["body_bytes"] or
                        not row["ordinal"] or not row["timestamp"] or
                        any(v is not None and v < 0 for c, v in row.items()
                            if c != "body_max_return_bytes") or
                        (row.get("body_max_return_bytes") or 0) < -1 or
                        any(row.get(c) not in (None, 0, 1) for c in MAC_FLAGS + ("body_detail", "video_repeat"))):
                    raise ValueError("invalid media metadata")
            except ValueError:
                prev = None
                seen["malformed_rows"] += 1
                continue
            row["key"] = (row["kind"], row["sequence"], row["timestamp"], row["body_bytes"])
            keys[row["key"]] += 1
            if prev and prev["stream"] != row["stream"]:
                prev = None
            if lost != 0:  # nonzero or unknown loss: break here and never use the row
                breaks["lost_before" if lost else "lost_before_unknown"] += 1
                prev = None
                continue
            joined = prev is not None
            if joined and row["ordinal"] != prev["ordinal"] + 1:
                breaks["ordinal_gap"] += 1
                joined = False
            elif joined and row["media_end"] - prev["media_end"] != 48 + row["body_bytes"]:
                breaks["media_end_mismatch"] += 1
                joined = False
            segments += not joined
            row["seg"] = prev["seg"] if joined else segments
            prev = row
            rows.append(row)
    if header is None:
        sys.exit(f"{path}: no header row found")
    if footer is None:
        warnings.append("missing #end footer; log may be truncated")
    elif not footer.isdigit():
        warnings.append("#end footer has no valid number")
    elif int(footer):
        warnings.append(f"{footer} trailing lost records")
    if seen["malformed_rows"]:
        warnings.append(f'{seen["malformed_rows"]} malformed rows')
    info = {"data_rows": seen["data_rows"], "usable_rows": len(rows), "footer_value": footer,
            "segments": segments, "segment_breaks": dict(breaks),
            "duplicate_key_rows": sum(keys[r["key"]] > 1 for r in rows)}
    return rows, keys, info, [f"{side}: {w}" for w in warnings]


def pair(win, win_keys, mac, mac_keys):
    """Return accepted runs of (win, mac) rows and counts of rejected matches."""
    index = {r["key"]: r for r in mac if mac_keys[r["key"]] == 1}
    runs, current = [], {}
    for w in win:
        m = index.get(w["key"]) if win_keys[w["key"]] == 1 else None
        if m is None:
            current.pop(w["seg"], None)
            continue
        offsets = (m["ordinal"] - w["ordinal"], m["media_end"] - w["media_end"])
        run = current.get(w["seg"])
        if run is None or run["mac_seg"] != m["seg"] or run["offsets"] != offsets:
            run = {"win_seg": w["seg"], "mac_seg": m["seg"], "offsets": offsets, "pairs": []}
            current[w["seg"]] = run
            runs.append(run)
        run["pairs"].append((w, m))
    multi = [r for r in runs if len(r["pairs"]) > 1]
    # A pause or capture change can split only one log. An offset may
    # change at that boundary but never within the same segment pair.
    offsets = defaultdict(set)
    for r in multi:
        offsets[r["win_seg"], r["mac_seg"]].add(r["offsets"])
    good = [r for r in multi if len(offsets[r["win_seg"], r["mac_seg"]]) == 1]
    ambiguous = sum(len(r["pairs"]) for r in multi) - sum(len(r["pairs"]) for r in good)
    return good, {"singleton": len(runs) - len(multi), "ambiguous_offsets": ambiguous}


def ms(ns):
    return None if ns is None else round(ns / 1e6, 4)


def summarize(values, duration):
    """Known/unknown counts, nearest-rank percentiles and max of a list."""
    vals = sorted(v for v in values if v is not None)
    value = ms if duration else lambda n: n
    entry = {"known": len(vals), "unknown": len(values) - len(vals)}
    for p in (50, 95, 99):
        entry[f"p{p}"] = value(vals[math.ceil(p * len(vals) / 100) - 1]) if vals else None
    entry["max"] = value(vals[-1]) if vals else None
    return entry


def stats(rows):
    out = {"packets": len(rows)}
    for field in MAC + MAC_DURATIONS + MAC_COUNTS:
        duration = field.endswith("_ns")
        out[field[:-3] + "_ms" if duration else field] = summarize([r[field] for r in rows], duration)
    out["delivery"] = {name: sum(r["delivered"] == code for r in rows)
                       for name, code in (("cancelled", 0), ("delivered", 1), ("unknown", None))}
    return out


def body_to_obs_ns(row):
    if None in (row["obs_start_ns"], row["body_end_ns"]):
        return None
    delay = row["obs_start_ns"] - row["body_end_ns"]
    return delay if delay >= 0 else None  # negative means OBS start was not recorded


def complete_sample(row):
    return (row["body_detail"] == 1 and (row["body_max_call"] or 0) > 0 and
            all(row[c] is not None for c in MAC_MAX_CALL + ("body_max_ns", "body_max_return_bytes")))


def sampling_stats(rows, selection_known):
    known = [r for r in rows if r["body_recv_ns"] is not None]
    slow = [r for r in known if r["body_recv_ns"] * 60 > 1_000_000_000]  # exactly > 1/60 s
    complete = sum(map(complete_sample, rows)) if selection_known else None
    slow_complete = sum(map(complete_sample, slow)) if selection_known and known else None
    gaps = [r["next_skipped"] for r in rows if r["next_skipped"] is not None]
    out = {"packets": len(rows), "body_recv_known": len(known),
           "next_video_intervals": len(gaps), "skipped_to_next_video": sum(gaps) if gaps else None,
           "next_write_ms": summarize([r["next_write"] for r in rows], True),
           "next_rwin_ms": summarize([r["next_rwin"] for r in rows], False),
           "slow_bodies": len(slow) if known else None,
           "complete_samples": complete, "slow_complete_samples": slow_complete,
           "slow_complete_fraction": (round(slow_complete / len(slow), 4)
                                      if slow and slow_complete is not None else None),
           "body_to_obs_ms": summarize([body_to_obs_ns(r) for r in rows], True)}
    for field in ("body_recv_ns", "body_ns", "body_calls", "body_cpu_ns", "body_max_ns",
                  "body_max_return_bytes", "read_gap_ns") + MAC_MAX_CALL:
        duration = field.endswith("_ns")
        out[field[:-3] + "_ms" if duration else field] = summarize([r[field] for r in rows], duration)
    return out


def video_sampling(runs):
    """Matched video by mode and selection; unsampled unread-after covers slow calls only."""
    groups = defaultdict(list)
    for run in runs:
        previous = None
        pairs = run["pairs"]
        for i, (_, r) in enumerate(pairs):
            if r["kind"] not in VIDEO_KINDS:
                continue
            following = pairs[i+1][0] if i+1 < len(pairs) else None
            video = dict(r, next_skipped=None,
                         next_write=write_ns(following) if following else None,
                         next_rwin=following["rwin_ms"] if following else None)
            # Attribute gaps to the preceding frame, never across pairing boundaries.
            if previous and previous["split"] == r["split"] and r["sequence"] > previous["sequence"]:
                previous["next_skipped"] = r["sequence"] - previous["sequence"] - 1
            groups[r["split"], r["body_detail"]].append(video)
            previous = video
    return {mode: {name: sampling_stats(groups[split, detail], detail is not None)
                   for name, detail in (("sampled", 1), ("unsampled", 0), ("unknown", None))}
            for mode, split in (("inline", 0), ("split", 1), ("unknown", None))}


def receive_detail(row):
    out = {c: row[c] for c in MAC_OPTIONAL if not c.endswith("_ns")}
    out.update({c[:-3] + "_ms": ms(row[c]) for c in MAC_DURATIONS})
    out["post_obs_ms"] = ms(row["post_obs_ns"])
    for c in ("body_detail", "body_cpu_ns") + MAC_MAX_CALL:
        if c.endswith("_ns"):
            out[c[:-3] + "_ms"] = ms(row[c])
        else:
            out[c] = row[c]
    return out


def write_ns(row):
    return None if None in (row["header_ns"], row["body_ns"]) else row["header_ns"] + row["body_ns"]


def slow_counts(rows):
    parts = {"header": [r["header_ns"] for r in rows], "body": [r["body_ns"] for r in rows],
             "total": [write_ns(r) for r in rows]}
    return {k: sum(v is not None and v > SLOW_NS for v in vals) for k, vals in parts.items()}


def qos_arm(row):
    requested, state = (row.get(c) for c in QOS)
    if requested is None and state is None:
        return "legacy"
    if requested == 0 and state == 0:
        return "normal"
    if requested == 1 and state == 1 and row["split"] == 1:
        return "raised"
    return "unconfirmed"


def send_arm(row):
    requested, effective, state = (row[c] for c in SNDBUF)
    if requested is None and effective is None and state is None:
        return "legacy"
    if state == 0 and requested == 0 and effective is None:
        return "automatic"
    if state == 1 and requested and effective is not None and effective >= requested:
        return "applied"
    return "fallback" if state == 2 else "unconfirmed"


def receive_arm(row, readings):
    """Classify large_buffers using all rcvbuf_bytes samples of this Mac stream."""
    if row["large_buffers"] is None:
        return "legacy"
    if not row["large_buffers"]:
        return "normal"
    if row["split"] != 1 or not readings:
        return "unconfirmed"
    return "large" if min(readings) >= LARGE_RCVBUF else "clamped"


def peak(values):
    return max((v for v in values if v is not None), default=None)


def distinct(values):
    return sorted(set(values), key=lambda v: (v is not None, v or 0))  # None = unknown


def observed(pairs, rcvbuf):
    """Settings and occupancy evidence for one matched run."""
    win, mac = zip(*pairs)
    readings = rcvbuf[mac[0]["stream"]]
    repeats = Counter(w["video_repeat"] for w in win if w["kind"] in VIDEO_KINDS)
    unread = [m["unread_bytes"] for m in mac if m["unread_bytes"] is not None]
    return {
        "windows": {
            "arms": sorted({send_arm(w) for w in win}),
            **{c: distinct(w[c] for w in win) for c in SNDBUF + ("sndbuf_bytes",)},
            "video_repeat": {"fresh": repeats[0], "repeated": repeats[1], "unknown": repeats[None]},
            # Snapshots around writes. A proxy that can miss peaks, not send buffer occupancy.
            "peak_inflight_proxy_bytes": peak(w[c] for w in win for c in ("inflight_before", "inflight_after"))},
        "mac": {
            "arms": sorted({receive_arm(m, readings) for m in mac}),
            **{c: distinct(m[c] for m in mac) for c in ("split", "large_buffers") + QOS},
            "rcvbuf_bytes": {"samples": len(readings), "min": min(readings, default=None),
                             "max": max(readings, default=None)},
            "unread_bytes": {"samples": len(unread), "max": peak(unread)},
            # Running maxima since this recording and connection began. Never sum them.
            "split_high_water": {c: peak(m[c] for m in mac) for c in HIGH_WATER}}}


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: pair_traces.py WINDOWS.tsv MAC.tsv")
    win, win_keys, win_info, win_warn = load(sys.argv[1], "windows", WIN, WIN_OPTIONAL)
    mac, mac_keys, mac_info, mac_warn = load(sys.argv[2], "mac", MAC, MAC_OPTIONAL + MAC_VIDEO + MAC_SOCKET)
    runs, rejected = pair(win, win_keys, mac, mac_keys)
    matched = [p for r in runs for p in r["pairs"]]
    # AC-067. Keep packet evidence, but never present a pooled Split
    # comparison when a reconnect or a control boundary changed QoS.
    by_qos = defaultdict(list)
    for _, m in matched:
        by_qos[qos_arm(m)].append(m)
    comparable = len(by_qos) <= 1 and "unconfirmed" not in by_qos
    if not comparable:
        mac_warn.append("mixed or unconfirmed QoS; see by_qos, pooled comparisons suppressed")
    # A failed large buffer session can revert to normal within one recording.
    if len({m["large_buffers"] for _, m in matched}) > 1:
        comparable = False
        mac_warn.append("mixed large_buffers; pooled comparisons suppressed")
    rcvbuf = defaultdict(list)
    for m in mac:
        if m["rcvbuf_bytes"] is not None:
            rcvbuf[m["stream"]].append(m["rcvbuf_bytes"])
    bad = {receive_arm(m, rcvbuf[m["stream"]]) for _, m in matched} & {"clamped", "unconfirmed"}
    if bad:
        comparable = False
        mac_warn.append(f'{"/".join(sorted(bad))} large_buffers (8 MiB rcvbuf_bytes not verified); '
                        "pooled comparisons suppressed")
    if len({tuple(w[c] for c in SNDBUF) for w, _ in matched}) > 1:
        comparable = False
        win_warn.append("mixed sndbuf settings; pooled comparisons suppressed")
    bad = {send_arm(w) for w, _ in matched} & {"fallback", "unconfirmed"}
    if bad:
        comparable = False
        win_warn.append(f'{"/".join(sorted(bad))} sndbuf_state; pooled comparisons suppressed')
    slow, details, previous = [], [], {}
    for run in runs:
        for i, (w, m) in enumerate(run["pairs"]):
            if (write_ns(w) or 0) <= SLOW_NS:
                continue
            prior = [p[1] for p in run["pairs"][max(0, i - 3):i]]  # same run only, oldest first
            previous.update((id(p), p) for p in prior)  # count shared neighbours once
            slow.append(m)
            details.append({
                "win_stream": w["stream"], "win_ordinal": w["ordinal"],
                "mac_stream": m["stream"], "mac_ordinal": m["ordinal"], "key": w["key"],
                "header_ms": ms(w["header_ns"]), "body_ms": ms(w["body_ns"]),
                "rwin_ms": w["rwin_ms"], "read_gap_ms": ms(m["read_gap_ns"]),
                "obs_ms": ms(m["obs_ns"]), **receive_detail(m),
                "previous": [{"mac_ordinal": p["ordinal"], "read_gap_ms": ms(p["read_gap_ns"]),
                              "obs_ms": ms(p["obs_ns"]), **receive_detail(p)} for p in prior]})
    json.dump({
        "note": "Association only, no causality; durations in ms; slow = header + body write",
        "slow_threshold_ms": SLOW_NS / 1e6,
        "warnings": win_warn + mac_warn, "windows": win_info, "mac": mac_info,
        "pairing": {"matched": len(matched), "unmatched_windows": win_info["data_rows"] - len(matched),
                    "unmatched_mac": mac_info["data_rows"] - len(matched), "rejected_matches": rejected,
                    "runs": [{"win_stream": r["pairs"][0][0]["stream"],
                              "mac_stream": r["pairs"][0][1]["stream"],
                              "win_first_ordinal": r["pairs"][0][0]["ordinal"],
                              "packets": len(r["pairs"]), "ordinal_offset": r["offsets"][0],
                              "media_end_offset": r["offsets"][1],
                              "observed": observed(r["pairs"], rcvbuf)} for r in runs]},
        "slow_writes": {"all_usable_windows": slow_counts(win),
                        "matched": slow_counts([w for w, _ in matched])},
        "receiver": {"all_matched": stats([m for _, m in matched]), "slow_packets": stats(slow),
                     "previous_3_of_slow": stats(list(previous.values())),
                     "by_qos": {arm: stats(rows) for arm, rows in by_qos.items()},
                     "by_mode": {name: stats([m for _, m in matched if m["split"] == code])
                                 for name, code in (("inline", 0), ("split", 1), ("unknown", None))} if comparable else None,
                     "video_sampling": video_sampling(runs) if comparable else None,
                     "recv_samples": [{"mac_stream": m["stream"], "mac_ordinal": m["ordinal"],
                                       **receive_detail(m)} for m in mac if m["body_sample_call"]]},
        "slow_packets": details}, sys.stdout, indent=2)
    print()


if __name__ == "__main__":
    main()
