"""Compare runs without and with the follow-up early WGC submission (build 39).

T is a tick whose wait submitted early for the first time (depth 1). Everything is
measured against T, whether or not a follow-up was submitted after it.
"""
import argparse
from collections import Counter
import csv
import json
from pathlib import Path


GUARD_NS = 12_000_000    # Slack that both checks of the sender require.
MINIMUM_COMMON = 30      # Provisional lower bound per side, not a significance test.
WORSE = 0.05
REPEATS = {1: "fresh", 2: "repeat"}
SKIPS = dict(enumerate("""submitted no_send gap chained repeated not_empty pending no_drain changed no_frame
    no_slack disabled stopped unavailable source invalid target late""".split()))
WGC = 2                  # Mode of a tick with app capture.
FRAME = """row lost_before stream expected_tick tick due_ns slot_ns actual_ns skipped mode outcome generation copied
    submitted_id dirty_after_id retry_result pending_end sent_id sent_ordinal early_state early_generation
    early_choice_id tick_state tick_generation tick_held_before tick_dequeued tick_choice_id pre_enabled
    pre_skip pre_drain_slack_ns pre_copy_slack_ns pre_generation pre_submitted_id sent_pre""".split()
FOLLOW = "follow_eligible follow_first_tick follow_skip pre_depth".split()
GPU = "kind stream generation job submit_tick result begin_qpc_ns end_qpc_ns".split()
PACKET = "stream ordinal kind sequence start_ns lost_before".split()


def read(path, names, optional=()):
    """Rows up to the first damage. A blank is None and never a zero."""
    rows, footer, intact = [], None, True
    with path.open(encoding="ascii", newline="") as file:
        reader = csv.reader(file, delimiter="\t")
        header = next(reader, [])
        found = [name for name in optional if name in header]
        missing = [name for name in (optional if found else ()) if name not in header]
        missing += [name for name in names if name not in header]
        if missing:
            raise ValueError(f"{path.name}: missing column {missing[0]}")
        columns = [(name, header.index(name)) for name in [*names, *found]]
        for cells in reader:
            if footer is not None:
                intact = False
                break
            try:
                if cells[:1] == ["#end"]:
                    footer = [int(c) for c in cells[1:]]
                    continue
                if len(cells) != len(header):
                    raise ValueError
                rows.append({name: int(cells[i]) if cells[i] else None for name, i in columns})
            except ValueError:
                intact = False
                break
    return rows, footer, intact, bool(found)


def positive(*values):
    return all(v is not None and v > 0 for v in values)


def percentile(values, p=99):
    values = sorted(values)
    return values[(len(values) * p + 99) // 100 - 1] if values else None


def link(rows, i, inside):
    """Why the next row does not continue this one, or None."""
    if i + 1 >= len(rows) or not inside(rows[i + 1]):
        return "boundary"
    a, b = rows[i], rows[i + 1]
    if b["lost_before"] != 0 or b["row"] != a["row"] + 1:
        return "log_loss"
    if b["stream"] != a["stream"]:
        return "stream_changed"
    if not positive(a["generation"]) or b["generation"] != a["generation"]:
        return "generation_changed"
    if None in (a["tick"], b["tick"]) or b["tick"] != a["tick"] + 1:
        return "slot_skipped"
    return None


def empty_poll(f):
    """Whether the regular poll of T completed and left nothing. None is unknown."""
    if f["tick_state"] != 1 or not positive(f["generation"]) or (
            not f["generation"] == f["tick_generation"] == f["pre_generation"]):
        return None
    cells = [f[n] for n in ("tick_dequeued", "tick_held_before", "tick_choice_id")]
    return None if any(c is None or c < 0 for c in cells) else not any(cells)


def common(rows, i, inside):
    """Why T is no common potential opportunity, or None. Uses only cells that
    both sides record before any follow-up could change them."""
    f = rows[i]
    if f["skipped"] != 0:
        return "t_skipped"
    if f["outcome"] != 1 or f["sent_id"] != f["pre_submitted_id"] or f["sent_pre"] != 1:
        return "first_not_sent"
    left = [f[n] for n in ("copied", "submitted_id", "pending_end", "dirty_after_id")]
    if None in left:
        return "unknown"
    if any(left):
        return "work_left"
    broken = link(rows, i, inside)
    if broken:
        return broken
    n = rows[i + 1]
    if n["early_state"] is None:
        return "no_early_poll"
    if n["early_state"] != 1 or n["early_generation"] != f["generation"]:
        return "early_poll_unusable"
    if n["early_choice_id"] is None or n["pre_drain_slack_ns"] is None:
        return "unknown"
    if not n["early_choice_id"]:
        return "no_candidate"
    return None if n["pre_drain_slack_ns"] >= GUARD_NS else "no_slack"


def after(rows, i, inside):
    """Local sends of T+1 to T+4 and why they end early, or None."""
    sends = []
    for j in range(i, i + 4):
        broken = link(rows, j, inside)
        if broken:
            return sends, broken
        if rows[j + 1]["outcome"] not in REPEATS:
            return sends, "not_sent"
        sends.append(REPEATS[rows[j + 1]["outcome"]])
    return sends, None


def attempt(n):
    """What the follow-up of a run with the option did at T+1."""
    if n["follow_eligible"] != 1:
        return "not_offered"
    if n["follow_skip"] is None:
        return "submitted" if n["pre_depth"] == 2 else "unknown"
    reason = SKIPS.get(n["follow_skip"], "unknown")
    return reason + "_after_queueing" if n["pre_depth"] else reason


def longest(sends):
    best = run = 0
    for s in sends:
        run = run + 1 if s == "repeat" else 0
        best = max(best, run)
    return best


def summarize(cases):
    known = [c for c in cases if c["sends"]]
    settled = [c for c in cases if c["cut"] is None]
    first = [c["sends"].index("repeat") + 1 if "repeat" in c["sends"] else None for c in settled]
    ticks = {(c["run"], c["stream"], c["tick"] + n) for c in settled
             for n, s in enumerate(c["sends"], 1) if s == "repeat"}
    immediate = sum(c["sends"][0] == "repeat" for c in known)
    return dict(
        cases=len(cases),
        t1=dict(known=len(known), repeats=immediate, rate=immediate / len(known) if known else None),
        t1_to_t4=dict(settled=len(settled), repeats=sum(c["sends"].count("repeat") for c in settled),
                      distinct_repeat_ticks=len(ticks),
                      distinct_per_case=len(ticks) / len(settled) if settled else None,
                      first_repeat=Counter(f"T+{n}" if n else "none" for n in first),
                      longest_run=Counter(longest(c["sends"]) for c in settled),
                      repeating_at_t4=sum(c["sends"][-1] == "repeat" for c in settled)),
        unsettled=Counter(c["cut"] for c in cases if c["cut"]))


def whole(rows):
    """Every scheduled slot of the selection."""
    sent = Counter(f["outcome"] for f in rows)
    repeats = [f for f in rows if f["outcome"] == 2]
    missed = sum(max(0, f["skipped"] or 0) for f in rows)
    # 1 no older job, 2 older job busy, 3 no time left for the retry.
    idle = sum(f["retry_result"] == 1 for f in repeats)
    busy = sum(f["retry_result"] in (2, 3) for f in repeats)
    slots = len(rows) + missed
    return dict(slots=slots, fresh=sent[1], repeats=len(repeats), missed=missed,
                # Rows that ended before their tick. Whether slots were missed there is unknown.
                rows_with_unknown_missed=sum(f["skipped"] is None for f in rows),
                other=len(rows) - sent[1] - len(repeats),
                repeat_rate=len(repeats) / slots if slots else None,
                repeats_without_older_job=idle, repeats_with_unfinished_job=busy,
                repeats_unclassified=len(repeats) - idle - busy)


def costs(path, rows, begin, end):
    """Optional files of the same run. A missing or damaged one gives None."""
    stem = path.name[:-len(".frames.tsv")]
    result = dict(late=[f["actual_ns"] - f["due_ns"] for f in rows if None not in (f["actual_ns"], f["due_ns"])],
                  gpu=None, audio=None)
    info = dict(gpu_jobs=None, gpu_unobserved=None, packets_missing=None)
    gpu = path.with_name(stem + ".gpu.tsv")
    if gpu.exists():
        events, footer, intact, _ = read(gpu, GPU)
        if intact and footer == [0, len(events), 0]:
            started = {(e["generation"], e["job"]): e["begin_qpc_ns"] for e in events
                       if e["kind"] == 2 and positive(e["begin_qpc_ns"])
                       and (begin is None or begin <= e["begin_qpc_ns"] < end)}
            done = {(e["generation"], e["job"]): e["end_qpc_ns"] for e in events
                    if e["kind"] == 5 and e["result"] == 1 and positive(e["end_qpc_ns"])}
            result["gpu"] = [done[job] - at for job, at in started.items() if job in done]
            info.update(gpu_jobs=len(started), gpu_unobserved=len(started) - len(result["gpu"]))
    packets = path.with_name(stem + ".packets.tsv")
    if packets.exists():
        lines, footer, intact, _ = read(packets, PACKET)
        if intact and footer == [0] and not any(p["lost_before"] for p in lines):
            # The ordinal joins video packets and ticks without comparing times.
            video = {(p["stream"], p["ordinal"]): p["sequence"] for p in lines if p["kind"] in (1, 4)}
            sent = [f for f in rows if f["outcome"] in REPEATS]
            info["packets_missing"] = sum(video.get((f["stream"], f["sent_ordinal"])) != f["tick"] for f in sent)
            spans = {}
            for f in sent:
                if positive(f["sent_ordinal"]):
                    low, high = spans.get(f["stream"], (f["sent_ordinal"],) * 2)
                    spans[f["stream"]] = min(low, f["sent_ordinal"]), max(high, f["sent_ordinal"])
            sounds = [p for p in lines if p["kind"] == 2]
            if all(p["start_ns"] is not None for p in sounds):
                result["audio"], last = [], {}
                for p in sounds:
                    low, high = spans.get(p["stream"], (1, 0))
                    # With BEGIN the selection is a time span. Audio before its first
                    # or after its last video packet belongs to it too.
                    if low <= p["ordinal"] <= high if begin is None else begin <= p["start_ns"] < end:
                        if p["stream"] in last:
                            result["audio"].append(p["start_ns"] - last[p["stream"]])
                        last[p["stream"]] = p["start_ns"]
    return result, info


def check_edges(path, rows, begin, end):
    """Refuse a selection that would cut through one row.

    due_ns is the slot of the expected tick and slot_ns that of the executed one.
    After missed slots they differ, and the row belongs to both sides of an edge
    between them. Neither keeping nor dropping it would give true counts."""
    for f in rows:
        due, slot = f["due_ns"], f["slot_ns"]
        if due is None or (slot is None and f["tick"] is not None):
            raise ValueError(f"{path.name}: row {f['row']} has no scheduled time")
        for name, edge in (("start", begin), ("end", end)):
            if slot is not None and due < edge <= slot:
                raise ValueError(f"{path.name}: the {name} of the selection falls into missed slots "
                                 f"(row {f['row']}), choose another BEGIN or --seconds")


def analyze(path, on, begin=None, seconds=180):
    everything, footer, intact, follows = read(path, FRAME, FOLLOW)
    if follows != on:
        raise ValueError(f"{path.name}: {'no ' if on else ''}follow-up columns in a run given as "
                         f"{'--on' if on else '--off'}")
    end = None if begin is None else begin + round(seconds * 1_000_000_000)

    def inside(f):
        return begin is None or begin <= f["due_ns"] < end

    if begin is not None:
        check_edges(path, everything, begin, end)
    selected = [i for i, f in enumerate(everything) if inside(f)]
    if not selected:
        raise ValueError(f"{path.name}: no ticks in the selection")
    rows = [everything[i] for i in selected]
    # Rows lost at the end of the selection are counted in the row after it.
    lost = [f["lost_before"] for f in rows + everything[selected[-1] + 1:selected[-1] + 2]]
    if any(f["pre_enabled"] != 1 for f in rows):
        raise ValueError(f"{path.name}: early submission was off or its state is unknown")
    if path.with_name(path.name[:-len(".frames.tsv")] + ".early.tsv").exists():
        raise ValueError(f"{path.name}: the early window trace was on")

    first, unknown_depth, polls, excluded, attempts = [], 0, Counter(), Counter(), Counter()
    disagreements = depth_errors = 0
    for i, f in enumerate(rows):
        if on and (f["pre_depth"] or 0) > 2:
            depth_errors += 1
        if not positive(f["pre_submitted_id"]):
            continue
        if on and f["pre_depth"] not in (1, 2):
            unknown_depth += 1
            continue
        if on and f["pre_depth"] == 2:
            continue
        empty = empty_poll(f)
        polls["unknown" if empty is None else "empty" if empty else "not_empty"] += 1
        if not empty:
            continue
        sends, cut = after(rows, i, inside)
        why = common(rows, i, inside)
        case = dict(run=str(path), stream=f["stream"], generation=f["generation"], tick=f["tick"],
                    pre_submitted_id=f["pre_submitted_id"], sends=sends, cut=cut, excluded=why, followup=None)
        if why:
            excluded[why] += 1
        else:
            n = rows[i + 1]
            if on:
                case["followup"] = attempt(n)
                attempts[case["followup"]] += 1
                disagreements += n["follow_eligible"] != 1 or n["follow_first_tick"] != f["tick"]
            else:
                disagreements += n["pre_skip"] != 3  # Refused as chained.
        first.append(case)
    shared = [c for c in first if c["excluded"] is None]
    samples, info = costs(path, rows, begin, end)
    covered = begin is None or (everything[0]["due_ns"] <= begin and any(f["due_ns"] >= end for f in everything))
    report = dict(
        run=path.name, complete=intact and footer == [0, len(everything), 0] and None not in lost,
        covers_selection=covered, footer=footer, lost_before=sum(n or 0 for n in lost),
        rows_without_wgc=sum(f["mode"] != WGC for f in rows),
        streams=len({f["stream"] for f in rows}),
        generations=len({f["generation"] for f in rows if positive(f["generation"])}),
        first_submission_polls=polls, first_submissions_with_unknown_depth=unknown_depth,
        depth_errors=depth_errors, not_common=excluded, disagreements=disagreements,
        # Without the option nothing shows whether a follow-up could have run.
        followup=attempts if on else None, common=summarize(shared), first_empty=summarize(first),
        whole=whole(rows), **info,
        p99_ns={name: percentile(values) if values else None for name, values in samples.items()})
    return report, first, rows, samples


def side(paths, on, seconds):
    reports, cases, rows, samples = [], [], [], dict(late=[], gpu=[], audio=[])
    for path, begin in paths:
        report, found, selected, values = analyze(path, on, begin, seconds)
        reports.append(report)
        cases += found
        rows += selected
        for name in samples:
            # One run without a measurement leaves the whole side unknown.
            samples[name] = (None if samples[name] is None or not values[name] else samples[name] + values[name])
    shared = [c for c in cases if c["excluded"] is None]
    total = dict(runs=len(reports), common=summarize(shared), first_empty=summarize(cases), whole=whole(rows),
                 followup=sum((r["followup"] for r in reports), Counter()) if on else None,
                 p99_ns={name: percentile(values) if values else None for name, values in samples.items()})
    return dict(runs=reports, total=total), cases


def change(a, b):
    if a is None or b is None:
        return dict(off=a, on=b, difference=None, relative=None)
    return dict(off=a, on=b, difference=b - a, relative=(b - a) / a if a > 0 else None)


def judge(off, on):
    """Never more than a reason to look further. It does not change any default."""
    a, b = off["total"], on["total"]
    t1 = change(a["common"]["t1"]["rate"], b["common"]["t1"]["rate"])
    net = change(a["common"]["t1_to_t4"]["distinct_per_case"], b["common"]["t1_to_t4"]["distinct_per_case"])
    reports = off["runs"] + on["runs"]
    open_points = [name for name, wrong in (
        ("too_few_common_opportunities",
         min(s["common"]["t1"]["known"] for s in (a, b)) < MINIMUM_COMMON),
        ("too_few_settled_opportunities",
         min(s["common"]["t1_to_t4"]["settled"] for s in (a, b)) < MINIMUM_COMMON),
        ("incomplete_trace", not all(r["complete"] and not r["lost_before"] for r in reports)),
        ("selection_not_covered", not all(r["covers_selection"] for r in reports)),
        ("not_only_wgc", any(r["rows_without_wgc"] for r in reports)),
        # Ticks without an image could hide repeats or be a cost of the option.
        ("not_sent_after_opportunity", any(s["common"]["unsettled"]["not_sent"] for s in (a, b))),
        ("inconsistent_trace", any(r["disagreements"] or r["depth_errors"]
                                   or r["first_submissions_with_unknown_depth"] for r in reports)),
        ("no_repeats_to_reduce", t1["off"] == 0 or net["off"] == 0)) if wrong]
    if open_points:
        result = "undecided"
    else:
        met = t1["relative"] <= -0.5 and net["difference"] < 0
        result = "reduction_met" if met else "reduction_not_met"
    p99 = {name: change(a["p99_ns"][name], b["p99_ns"][name]) for name in a["p99_ns"]}
    return dict(result=result, undecided_because=open_points, t1_repeat_rate=t1,
                t1_to_t4_repeat_ticks_per_case=net,
                all_first_empty_t1_repeat_rate=change(a["first_empty"]["t1"]["rate"], b["first_empty"]["t1"]["rate"]),
                whole_run_repeat_rate=change(a["whole"]["repeat_rate"], b["whole"]["repeat_rate"]), p99_ns=p99,
                hold_because=[name for name, c in p99.items() if c["relative"] is not None and c["relative"] > WORSE],
                unknown_costs=[name for name, c in p99.items() if c["relative"] is None])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    text = "run.frames.tsv, optionally with the start of the selection as QPC time"
    for name in ("--off", "--on"):
        parser.add_argument(name, nargs="+", action="append", required=True, metavar=("FILE", "BEGIN"), help=text)
    parser.add_argument("--seconds", type=float, default=180, help="length from BEGIN, end excluded (default 180)")
    parser.add_argument("--qpc-hz", type=int, help="BEGIN is in raw QPC ticks of this frequency instead of ns")
    parser.add_argument("--details", action="store_true", help="include every first empty poll")
    args = parser.parse_args()
    if args.seconds <= 0 or (args.qpc_hz is not None and args.qpc_hz <= 0):
        parser.error("--seconds and --qpc-hz must be positive")
    sides = []
    for given in (args.off, args.on):
        paths = []
        for item in given:
            path = Path(item[0])
            if len(item) > 2 or not path.name.endswith(".frames.tsv") or (len(item) == 2 and not item[1].isdigit()):
                parser.error("expected FILE.frames.tsv [BEGIN] after each --off and --on")
            begin = int(item[1]) if len(item) == 2 else None
            if begin is not None and args.qpc_hz:
                begin = begin // args.qpc_hz * 1_000_000_000 + begin % args.qpc_hz * 1_000_000_000 // args.qpc_hz
            paths.append((path, begin))
        sides.append(paths)
    every = sides[0] + sides[1]
    if len({path.resolve() for path, _ in every}) != len(every):
        parser.error("the same run was given twice")
    if len({begin is None for _, begin in every}) != 1:
        parser.error("give BEGIN for every run or for none")
    try:
        off, off_cases = side(sides[0], False, args.seconds)
        on, on_cases = side(sides[1], True, args.seconds)
        result = dict(off=off, on=on, comparison=judge(off, on))
        if args.details:
            result["cases"] = dict(off=off_cases, on=on_cases)
        print(json.dumps(result, indent=2))
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
