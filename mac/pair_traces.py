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
IDENT = ("stream", "ordinal", "media_end", "kind", "sequence", "timestamp", "body_bytes")
WIN = ("header_ns", "body_ns", "rwin_ms")
MAC = ("read_gap_ns", "obs_ns", "lock_wait_ns", "lock_hold_ns", "grow_ns",
       "convert_ns", "post_obs_ns", "header_recv_ns", "body_recv_ns")
MAC_DURATIONS = ("queue_wait_ns", "backpressure_ns", "body_max_ns",
                 "body_sample_recv_ns", "body_sample_cpu_ns")
MAC_COUNTS = ("queue_depth", "body_max_call", "body_max_offset_bytes", "body_max_request_bytes",
              "body_sample_unread_before_bytes", "body_sample_unread_after_bytes")
MAC_FLAGS = ("split", "delivered")
MAC_OPTIONAL = MAC_DURATIONS + MAC_COUNTS + MAC_FLAGS + ("body_max_return_bytes", "body_sample_call")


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
                        any(row.get(c) not in (None, 0, 1) for c in MAC_FLAGS)):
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


def stats(rows):
    out = {"packets": len(rows)}
    for field in MAC + MAC_DURATIONS + MAC_COUNTS:
        vals = sorted(r[field] for r in rows if r[field] is not None)
        duration = field.endswith("_ns")
        value = ms if duration else lambda n: n
        entry = {"known": len(vals), "unknown": len(rows) - len(vals)}
        for p in (50, 95, 99):  # nearest-rank percentiles
            entry[f"p{p}"] = value(vals[math.ceil(p * len(vals) / 100) - 1]) if vals else None
        entry["max"] = value(vals[-1]) if vals else None
        out[field[:-3] + "_ms" if duration else field] = entry
    out["delivery"] = {name: sum(r["delivered"] == code for r in rows)
                       for name, code in (("cancelled", 0), ("delivered", 1), ("unknown", None))}
    return out


def receive_detail(row):
    out = {c: row[c] for c in MAC_OPTIONAL if not c.endswith("_ns")}
    out.update({c[:-3] + "_ms": ms(row[c]) for c in MAC_DURATIONS})
    out["post_obs_ms"] = ms(row["post_obs_ns"])
    return out


def write_ns(row):
    return None if None in (row["header_ns"], row["body_ns"]) else row["header_ns"] + row["body_ns"]


def slow_counts(rows):
    parts = {"header": [r["header_ns"] for r in rows], "body": [r["body_ns"] for r in rows],
             "total": [write_ns(r) for r in rows]}
    return {k: sum(v is not None and v > SLOW_NS for v in vals) for k, vals in parts.items()}


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: pair_traces.py WINDOWS.tsv MAC.tsv")
    win, win_keys, win_info, win_warn = load(sys.argv[1], "windows", WIN)
    mac, mac_keys, mac_info, mac_warn = load(sys.argv[2], "mac", MAC, MAC_OPTIONAL)
    runs, rejected = pair(win, win_keys, mac, mac_keys)
    matched = [p for r in runs for p in r["pairs"]]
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
                              "media_end_offset": r["offsets"][1]} for r in runs]},
        "slow_writes": {"all_usable_windows": slow_counts(win),
                        "matched": slow_counts([w for w, _ in matched])},
        "receiver": {"all_matched": stats([m for _, m in matched]), "slow_packets": stats(slow),
                     "previous_3_of_slow": stats(list(previous.values())),
                     "by_mode": {name: stats([m for _, m in matched if m["split"] == code])
                                 for name, code in (("inline", 0), ("split", 1), ("unknown", None))},
                     "recv_samples": [{"mac_stream": m["stream"], "mac_ordinal": m["ordinal"],
                                       **receive_detail(m)} for m in mac if m["body_sample_call"]]},
        "slow_packets": details}, sys.stdout, indent=2)
    print()


if __name__ == "__main__":
    main()
