"""Separate what happened around the regular poll after each early WGC submission (build 38).

Reports observations only. Callbacks, presents and frames are never paired one to one.
"""
import argparse
from bisect import bisect_left
from collections import Counter
import csv
from decimal import Decimal, InvalidOperation
import json
from pathlib import Path

from analyze_wgc import interval


MINIMUM_EMPTY = 5  # Exploratory lower bound, not a significance test.
OUTCOMES = {1: "fresh", 2: "repeat", 3: "synthetic", 4: "waiting", 5: "blocked", 6: "reconfigure",
            7: "reset", 8: "aborted", 9: "partial_write", 10: "write_failed", 11: "capture_failed"}
END_REASONS = {1: "completed", 2: "submit_failed", 3: "poll_failed", 4: "capture_closed", 5: "stopped"}
NEXT_EARLY = {1: "no_window", 2: "due", 3: "outside", 4: "unregistered", 5: "timer", 6: "late",
              7: "prepare", 8: "failed"}
POLLS = {1: "t", 2: "next_early", 3: "next"}
DRAIN = "state generation held_before first_id last_id dequeued replaced limit choice_id".split()
FRAME = """row lost_before stream expected_tick tick slot_ns outcome generation
    selected_state selected_schedule_ns copied submitted_id pending_before retry_result pending_end
    collected_id sent_id pre_generation pre_submitted_id pre_job sent_pre
    pre_discarded_id""".split() + [p + name for p in ("early_", "tick_") for name in DRAIN]
POLL = "tick state begin_qpc_ns end_qpc_ns first_id last_id dequeued limit choice_id".split()
EARLY = """row lost_before stream generation submit_tick end_reason begin_qpc_ns submit_end_qpc_ns
    close_qpc_ns source_id source_stamp_ns next_wait_result next_early_reason first_id first_poll
    first_stamp_ns first_stamp_from callbacks callbacks_missing callbacks_omitted""".split() + [
    f"callback{i}_qpc_ns" for i in range(1, 9)] + [
    p + name for p in ("t_", "next_early_", "next_") for name in POLL]
GPU = "row lost_before kind generation job result begin_qpc_ns end_qpc_ns pass".split()


def load(path, names):
    """Rows as dicts. A blank is None and -1 stays -1. Zero is a measured zero."""
    rows, footer, broken = [], None, False
    with path.open(encoding="ascii", newline="") as file:
        reader = csv.reader(file, delimiter="\t")
        header = next(reader, [])
        missing = [name for name in names if name not in header]
        if missing:
            raise ValueError(f"{path.name}: missing column {missing[0]}")
        columns = [(name, header.index(name)) for name in names]
        for cells in reader:
            if footer is not None:
                broken = True
                break
            try:
                if cells[:1] == ["#end"] and len(cells) == 4:
                    footer = tuple(map(int, cells[1:]))
                elif len(cells) == len(header):
                    row = {name: int(cells[i]) if cells[i] else None for name, i in columns}
                    broken |= row["row"] != len(rows) + 1 or row["lost_before"] != 0
                    rows.append(row)
                else:
                    broken = True
            except ValueError:
                broken = True
    status, written, lost = footer or (None, None, None)
    sound = not broken and written == len(rows)
    # At a limit the rows written before it are still whole. The rest is unknown.
    return rows, dict(rows=len(rows), bytes=path.stat().st_size, status=status, lost=lost,
                      complete=sound and status == 0 and lost == 0,
                      usable=sound and status in (0, 1))


def positive(*values):
    return all(v is not None and v > 0 for v in values)


def follows(a, b):
    """Never bridge a skipped slot, a lost row, another stream or generation."""
    return (a["row"] + 1 == b["row"] and None not in (a["tick"], b["tick"]) and 0 <= a["tick"]
            and a["tick"] + 1 == b["tick"] and positive(a["stream"], a["generation"])
            and (a["stream"], a["generation"]) == (b["stream"], b["generation"]))


def classify(f):
    """The regular poll of tick T, whose wait had submitted early."""
    if f["tick_state"] is None:
        return "poll_skipped"
    if f["tick_state"] == 2:
        return "poll_failed"
    if (f["tick_state"] != 1 or not positive(f["generation"])
            or not f["generation"] == f["tick_generation"] == f["pre_generation"]):
        return "unknown"
    taken, choice, held = f["tick_dequeued"], f["tick_choice_id"], f["tick_held_before"]
    submitted, copied = f["submitted_id"], f["copied"]
    if any(v is None or v < 0 for v in (taken, choice, held, submitted, copied)):
        return "unknown"
    if submitted:
        return "regular_submit" if choice == submitted else "unknown"
    if choice:
        return "copied_not_submitted" if copied else "chosen_not_copied"
    return "empty" if taken == held == copied == 0 else "unknown"


def repeat_state(f):
    if f["outcome"] != 2:
        return None
    if f["retry_result"] == 1 and f["pending_before"] == 0:
        return "no_prior"
    if f["retry_result"] == 2 and (f["pending_before"] or 0) > 0:
        return "retry_busy"
    return "unknown"


def neighbour(f):
    return dict(tick=f["tick"], outcome=OUTCOMES.get(f["outcome"], "unknown"),
                repeat_state=repeat_state(f), submitted_id=f["submitted_id"],
                collected_id=f["collected_id"], sent_id=f["sent_id"], sent_pre=f["sent_pre"],
                pending_end=f["pending_end"])


def around(rows, i, sound):
    """T-1 to T+3. None where the connection to T is not certain."""
    ticks = {0: rows[i]}
    if sound:
        for step, last in ((-1, -1), (1, 3)):
            j = i
            for offset in range(step, last + step, step):
                k = j + step
                if not 0 <= k < len(rows) or not follows(*((rows[k], rows[j]) if step < 0 else (rows[j], rows[k]))):
                    break
                ticks[offset] = rows[k]
                j = k
    return {n: ticks.get(n) for n in range(-1, 4)}


def early_image(ticks):
    """Where the image of the early submission went, as far as T to T+3 show it."""
    job = ticks[0]["pre_submitted_id"]
    # IDs start again with every generation.
    if not positive(ticks[0]["generation"]) or ticks[0]["generation"] != ticks[0]["pre_generation"]:
        return "unknown"
    for n in range(4):
        f = ticks[n]
        if f is None:
            return "unknown"
        if f["pre_discarded_id"] == job:
            return "superseded"
        if f["outcome"] == 1 and f["sent_id"] == job:
            return "sent_t" + (f"+{n}" if n else "") if f["sent_pre"] == 1 else "unknown"
    return "not_seen"


def position(at, begin, end):
    """Against one poll. Closer than the 100 ns unit of a frame time is a tie."""
    if not positive(at, begin, end) or begin >= end or min(abs(at-begin), abs(at-end)) < 100:
        return "unknown"
    return "before" if at < begin else "during" if at < end else "after"


def same_poll(window, prefix, tick, drain):
    """Exact cells. A blank state means no poll and never equals a zero."""
    state = tick[drain + "state"]
    target = None if state is None else tick["expected_tick" if drain == "early_" else "tick"]
    return (window[prefix + "tick"] == target
            and (state is None or tick[drain + "generation"] == window["generation"])
            and all(window[prefix + name] == tick[drain + name]
                    for name in ("state", "first_id", "last_id", "dequeued", "limit", "choice_id")))


def match(frame, following, window):
    """Whether both files describe the same submission and polls. None if they do."""
    if window["source_id"] != frame["pre_submitted_id"]:
        return "mismatch"
    if window["end_reason"] != 1:
        # Keep the reason for the end. Only polls that it reached can disagree.
        for prefix, tick, drain in (("t_", frame, "tick_"), ("next_early_", following, "early_"),
                                    ("next_", following, "tick_")):
            if tick and window[prefix + "state"] is not None and not same_poll(window, prefix, tick, drain):
                return "mismatch"
        return "ended_early"
    if frame["tick"] is None or frame["expected_tick"] != frame["tick"]:
        return "tick_skipped"
    if frame["generation"] != frame["pre_generation"]:
        return "mismatch"
    if following is None or following["expected_tick"] != following["tick"]:
        return "next_unlinked"
    if (window["t_state"] != 1 or window["next_state"] != 1 or window["next_early_state"] not in (None, 1)
            or not same_poll(window, "t_", frame, "tick_")
            or not same_poll(window, "next_early_", following, "early_")
            or not same_poll(window, "next_", following, "tick_")):
        return "mismatch"
    return None


def phases(w):
    """Consecutive spans from the end of the submission to the end of the window."""
    if w["close_qpc_ns"] != w["next_end_qpc_ns"]:
        return None
    if w["next_early_state"] is None and not (
            w["next_early_begin_qpc_ns"] is None and w["next_early_end_qpc_ns"] is None):
        return None
    marks = [w["submit_end_qpc_ns"], w["t_begin_qpc_ns"], w["t_end_qpc_ns"]]
    names = ["before_t", "during_t"]
    if w["next_early_state"] == 1:
        marks += [w["next_early_begin_qpc_ns"], w["next_early_end_qpc_ns"]]
        names += ["t_to_next_early", "during_next_early"]
    marks += [w["next_begin_qpc_ns"], w["next_end_qpc_ns"]]
    names += ["to_next", "during_next"]
    if not positive(w["begin_qpc_ns"], *marks) or not w["begin_qpc_ns"] < marks[0] or any(
            a >= b for a, b in zip(marks, marks[1:])):
        return None
    return [("during_submit", w["begin_qpc_ns"], marks[0])] + list(zip(names, marks, marks[1:]))


def count(times, spans):
    """Entries per span. None is unknown, either as a whole or for a tie."""
    if times is None or spans is None:
        return None
    result = {name: interval(times, a, b)[0] for name, a, b in spans}
    result["after_t"], result["first_after_t_ns"] = interval(times, spans[2][2], spans[-1][2])
    return result


def callback_times(w):
    times = [w[f"callback{i}_qpc_ns"] for i in range(1, 9)]
    times = [t for t in times if t is not None]
    if (w["callbacks_missing"] != 0 or w["callbacks_omitted"] != 0
            or w["callbacks"] != len(times) or not all(t > 0 for t in times)):
        return None
    return sorted(times)


def first_source(ticks, window, spans):
    """First frame dequeued after the early submission and its own time."""
    if window:
        poll = POLLS.get(window["first_poll"])
        if spans is None:
            return dict(poll="unknown")
        if window["first_id"] is None:
            return dict(poll="none", id=None)
        if poll is None or window[poll + "_first_id"] != window["first_id"]:
            return dict(poll="unknown")
        stamp, end = window["first_stamp_ns"], window[poll + "_end_qpc_ns"]
        valid = positive(stamp) and stamp <= end
        return dict(poll=poll, id=window["first_id"],
                    acquired_from_ns=window[poll + "_begin_qpc_ns"], acquired_until_ns=end,
                    stamp_ns=stamp, stamp="valid" if valid else "not_recorded" if stamp is None else "invalid",
                    stamp_against_t=position(stamp, window["t_begin_qpc_ns"], window["t_end_qpc_ns"])
                    if valid else "unknown",
                    stamp_against_submit=position(stamp, window["begin_qpc_ns"], window["submit_end_qpc_ns"])
                    if valid else "unknown")
    # Without the new trace. Poll times and the time of a replaced frame are not in the old files.
    for poll, f, drain in (("t", ticks[0], "tick_"), ("next_early", ticks[1], "early_"),
                           ("next", ticks[1], "tick_")):
        if f is None:
            return dict(poll="unknown")
        if poll == "next_early" and f[drain + "state"] is None:
            continue
        if f[drain + "state"] != 1 or f[drain + "generation"] != ticks[0]["pre_generation"]:
            return dict(poll="unknown")
        if f[drain + "dequeued"]:
            first = f[drain + "first_id"]
            known = (positive(first, f["slot_ns"]) and first == f["tick_choice_id"]
                     and f["selected_state"] == 1 and f["selected_schedule_ns"] is not None)
            stamp = f["slot_ns"] + f["selected_schedule_ns"] if known else None
            return dict(poll=poll, id=first, stamp_ns=stamp, stamp="valid" if known else "not_recorded",
                        stamp_against_t="unknown", stamp_against_submit="unknown")
    return dict(poll="none", id=None)


def gpu_job(events, sound, frame, spans):
    """The early job. A fence time is an upper bound that includes the notification."""
    result = dict(fence="unknown", collected_by="unknown")
    if not sound:
        return result
    rows = [e for e in events.get(frame["pre_job"], []) if e["generation"] == frame["pre_generation"]]
    if sum(e["kind"] == 2 for e in rows) != 1:
        return result
    fences = [e for e in rows if e["kind"] == 5]
    if len(fences) == 1:
        done = fences[0]["result"] == 1 and positive(fences[0]["end_qpc_ns"])
        result["fence"] = "unobserved" if not done else (
            position(fences[0]["end_qpc_ns"], spans[2][1], spans[2][2]) if spans else "observed")
    success = [e for e in rows if e["kind"] == 3 and e["result"] == 1]
    dropped = any(e["kind"] == 4 for e in rows)
    result["collected_by"] = (f"pass_{success[0]['pass']}" if len(success) == 1 and not dropped else
                              "discarded" if dropped and not success else
                              "unknown" if success or dropped else "not_collected")
    result["busy_maps"] = sum(e["kind"] == 3 and e["result"] == 2 for e in rows)
    return result


class Presents:
    """PresentMon rows on the same QPC clock. Display times are estimates of that tool."""
    # present column, ms from it to the call, ms from the column to the display
    KNOWN = (("QPCTime", None, "msUntilDisplayed"), ("TimeInQPC", None, "msUntilDisplayed"),
             ("CPUStartQPC", "CPUBusy", "DisplayLatency"))

    def __init__(self, path, hz, process=None, swapchain=None, columns=None, loss_checked=False):
        self.loss_checked = loss_checked
        with path.open(encoding="utf-8-sig", newline="") as file:
            reader = csv.DictReader(file)
            names = {name.lower(): name for name in reader.fieldnames or []}
            chosen = [columns] if columns else [
                c for c in self.KNOWN if all(n is None or n.lower() in names for n in c)]
            if not chosen or any(n and n.lower() not in names for n in chosen[0]):
                raise ValueError("PresentMon file needs a raw QPC column. Use its QPC option or --pm-columns")
            start, call, display = (names[n.lower()] if n else None for n in chosen[0])
            pid, chain = names.get("processid"), names.get("swapchainaddress")
            sources, presents, displays = set(), [], []
            for row in reader:
                if ((process is not None and (not pid or row[pid] != str(process)))
                        or (swapchain is not None and (not chain or (row[chain] or "").lower() != swapchain.lower()))):
                    continue
                sources.add((row[pid] if pid else None, row[chain] if chain else None))
                if not (row[start] or "").isdigit():
                    raise ValueError("PresentMon row without raw QPC ticks")
                ticks = int(row[start])
                base = ticks // hz * 1_000_000_000 + ticks % hz * 1_000_000_000 // hz
                offset = self.ns(row[call]) if call else 0
                shown = self.ns(row[display])
                presents.append(None if offset is None else base + offset)
                displays.append((base, base + shown if shown else None))
        if not presents:
            raise ValueError("no matching PresentMon rows")
        if len(sources) > 1:
            raise ValueError("several processes or swap chains. Select one with --pm-process and --pm-swapchain")
        self.columns = dict(present=start, call_offset=call, display_offset=display)
        self.rows = len(presents)
        self.unknown_presents = presents.count(None)
        self.undisplayed = sum(d is None for _, d in displays)
        self.presents = sorted(p for p in presents if p is not None)
        self.displays = sorted(d for _, d in displays if d is not None)
        self.gaps = sorted(base for base, d in displays if d is None)
        self.first, self.last = min(b for b, _ in displays), max(b for b, _ in displays)

    @staticmethod
    def ns(text):
        """Blank and NA are unknown. The offsets are never negative."""
        try:
            value = Decimal(text or "NA")
            return int(value * 1_000_000) if value.is_finite() and value >= 0 else None
        except InvalidOperation:
            return None

    def observe(self, spans):
        if spans is None:
            return None, None
        begin, end = spans[0][1], spans[-1][2]
        if not self.first < begin < end < self.last:
            return None, None
        # A present without a display time could belong to any display soon after it.
        near = bisect_left(self.gaps, end) > bisect_left(self.gaps, begin - 100_000_000)
        return (None if self.unknown_presents else self.settle(count(self.presents, spans)),
                None if near else self.settle(count(self.displays, spans)))

    def settle(self, counts):
        """The CSV does not show lost ETW events, so an unchecked zero is unknown."""
        return counts if self.loss_checked else {name: n or None for name, n in counts.items()}


def summarize(cases, kind):
    """For one kind of event. Each span keeps its own unknown count."""
    result = {}
    for name in ("before_t", "during_t", "after_t", "t_to_next_early", "during_next_early", "to_next",
                 "during_next"):
        values = [c[kind].get(name) if c[kind] else None for c in cases
                  if not (c[kind] and name not in c[kind])]
        known = [v for v in values if v is not None]
        result[name] = dict(windows=len(values), none=known.count(0), some=sum(v > 0 for v in known),
                            events=sum(known), unknown=len(values) - len(known))
    gaps = sorted(c[kind]["first_after_t_ns"] for c in cases
                  if c[kind] and c[kind]["first_after_t_ns"] is not None)
    result["first_after_t_ns"] = (dict(min=gaps[0], p50=gaps[(len(gaps)-1)//2], max=gaps[-1])
                                  if gaps else None)
    return result


def known_callbacks(case):
    """Before, during and after T's poll are all known. A measured zero counts."""
    return case["observation"] == "observed" and case["callbacks"] is not None and all(
        case["callbacks"][name] is not None for name in ("before_t", "during_t", "after_t"))


def aggregate(cases, presents=False):
    """Totals per class of the regular poll, so that the control group stays separate."""
    report = {}
    for name in sorted({c["poll"] for c in cases}):
        group = [c for c in cases if c["poll"] == name]
        entry = dict(cases=len(group), flags=Counter(f for c in group for f in c["flags"]),
                     outcomes={label: Counter(c["ticks"][label]["outcome"] if c["ticks"][label] else "unknown"
                                              for c in group) for label in group[0]["ticks"]},
                     next_repeat_state=Counter(c["ticks"]["T+1"]["repeat_state"] for c in group
                                               if c["ticks"]["T+1"] and c["ticks"]["T+1"]["repeat_state"]),
                     early_image=Counter(c["early_image"] for c in group),
                     observation=Counter(c["observation"] for c in group),
                     first_source=Counter(c["first_source"]["poll"] for c in group),
                     first_source_time=Counter(c["first_source"].get("stamp", "unknown") for c in group
                                               if c["first_source"]["poll"] in POLLS.values()),
                     first_source_time_against_t=Counter(
                         c["first_source"].get("stamp_against_t", "unknown") for c in group
                         if c["first_source"]["poll"] in POLLS.values()),
                     next_early=Counter(c["next_early"] for c in group),
                     fence_against_t=Counter(c["gpu"]["fence"] for c in group),
                     collected_by=Counter(c["gpu"]["collected_by"] for c in group),
                     known_callback_windows=sum(map(known_callbacks, group)),
                     callbacks=summarize(group, "callbacks"))
        if presents:
            entry.update(presents=summarize(group, "presents"),
                         estimated_displays=summarize(group, "displays"))
        report[name] = entry
    observed = sum(c["poll"] == "empty" and c["observation"] == "observed" for c in cases)
    valid = sum(c["poll"] == "empty" and known_callbacks(c) for c in cases)
    return dict(early_submissions=len(cases), polls=report,
                empty=sum(c["poll"] == "empty" for c in cases), observed_empty=observed,
                known_callback_empty=valid,
                judgement="hold" if valid < MINIMUM_EMPTY else "describe_only")


def analyze(path, stream=None, first_tick=None, last_tick=None, presents=None):
    stem = path.name[:-len(".early.tsv" if path.name.endswith(".early.tsv") else ".frames.tsv")]
    traced = path.name.endswith(".early.tsv")
    report = {"run": path.name}
    frames, report["frames"] = load(path.with_name(stem + ".frames.tsv"), FRAME)
    sound = report["frames"]["complete"]
    windows, windows_usable = {}, False
    if traced:
        rows, report["early"] = load(path, EARLY)
        windows_usable = report["early"]["usable"]
        for w in rows:
            windows.setdefault((w["stream"], w["generation"], w["submit_tick"]), []).append(w)
        report["early"]["end_reasons"] = Counter(END_REASONS.get(w["end_reason"], "unknown") for w in rows)
    events, gpu_sound = {}, False
    gpu_path = path.with_name(stem + ".gpu.tsv")
    if gpu_path.exists():
        rows, report["gpu"] = load(gpu_path, GPU)
        gpu_sound = report["gpu"]["complete"]
        for e in rows:
            events.setdefault(e["job"], []).append(e)

    cases, used = [], set()
    for i, f in enumerate(frames):
        if not positive(f["pre_submitted_id"]):
            continue
        key = f["stream"], f["pre_generation"], f["expected_tick"]
        used.add(key)
        tick = f["tick"]
        if ((stream is not None and stream != f["stream"])
                or (first_tick is not None and (tick is None or tick < first_tick))
                or (last_tick is not None and (tick is None or tick > last_tick))):
            continue
        ticks = around(frames, i, sound)
        found = windows.get(key, [])
        window = spans = None
        if not traced:
            observation = "not_traced"
        elif not windows_usable or not sound:
            observation = "file_incomplete"
        elif not found:
            observation = "not_recorded"
        elif len(found) > 1:
            observation = "mismatch"
        else:
            observation = match(f, ticks[1], found[0])
            if observation is None:
                spans = phases(found[0])
                window = found[0] if spans else None
                observation = "observed" if spans else "invalid_times"
        flags = [name for name, on in (("held", (f["tick_held_before"] or 0) > 0),
                                       ("replaced", (f["tick_replaced"] or 0) > 0),
                                       ("dequeue_limit", f["tick_limit"] == 1),
                                       ("readback_pending", (f["pending_end"] or 0) > 0)) if on]
        reason = window["next_early_reason"] if window else None
        if window and window["next_early_state"] is not None:
            next_early = "failed" if window["next_early_state"] != 1 else (
                "dequeued" if window["next_early_dequeued"] else "empty")
        else:
            next_early = "skipped_" + NEXT_EARLY[reason] if reason in NEXT_EARLY else "unknown"
        shown = presents.observe(spans) if presents else (None, None)
        cases.append(dict(
            run=stem, stream=f["stream"], generation=f["generation"], tick=tick,
            pre_submitted_id=f["pre_submitted_id"], pre_job=f["pre_job"],
            poll=classify(f) if sound else "unknown", flags=flags, observation=observation,
            end_reason=END_REASONS.get(found[0]["end_reason"], "unknown") if len(found) == 1 else None,
            ticks={"T" + (f"{n:+d}" if n else ""): neighbour(t) if t else None for n, t in ticks.items()},
            early_image=early_image(ticks) if sound else "unknown",
            # With the trace, never fall back to a weaker answer without saying so.
            first_source=first_source(ticks, window, spans) if window or (not traced and sound)
            else dict(poll="unknown"),
            next_early=next_early, gpu=gpu_job(events, gpu_sound, f, spans),
            callbacks=count(callback_times(window), spans) if window else None,
            presents=shown[0], displays=shown[1]))
    if traced:
        report["early"]["windows_without_submission_row"] = sum(
            len(found) for key, found in windows.items() if key not in used)
    if presents:
        report["presentmon"] = dict(columns=presents.columns, rows=presents.rows,
                                    loss_checked=presents.loss_checked,
                                    unknown_presents=presents.unknown_presents,
                                    without_display_time=presents.undisplayed)
    report.update(aggregate(cases, presents is not None))
    return report, cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", type=Path, nargs="+", metavar="path",
                        help="run.early.tsv, or run.frames.tsv for a run without the early window trace")
    parser.add_argument("--stream", type=int)
    parser.add_argument("--first-tick", type=int)
    parser.add_argument("--last-tick", type=int)
    parser.add_argument("--details", action="store_true", help="include every early submission")
    parser.add_argument("--presentmon", type=Path, help="CSV with raw QPC ticks from the same Windows session")
    parser.add_argument("--qpc-hz", type=int, help="QPC frequency of that PC, required with --presentmon")
    parser.add_argument("--pm-process", type=int, help="process ID to select")
    parser.add_argument("--pm-swapchain", help="swap chain address to select")
    parser.add_argument("--pm-columns", nargs=2, metavar=("PRESENT_QPC", "MS_UNTIL_DISPLAYED"),
                        help="column names if they are not recognized")
    parser.add_argument("--pm-loss-checked", action="store_true",
                        help="the PresentMon console was checked and reported no lost ETW events")
    args = parser.parse_args()
    if any(not p.name.endswith((".early.tsv", ".frames.tsv")) for p in args.paths):
        parser.error("expected .early.tsv or .frames.tsv")
    if len({p.resolve().with_name(p.name.rsplit(".", 2)[0]) for p in args.paths}) != len(args.paths):
        parser.error("the same run was given twice")
    bounds = args.stream, args.first_tick, args.last_tick
    if any(b is not None for b in bounds) and len(args.paths) > 1:
        parser.error("a selection applies to one run")
    if args.stream is None and any(b is not None for b in bounds):
        parser.error("tick bounds require --stream")
    if (args.first_tick or 0) < 0 or (args.last_tick is not None and args.last_tick < (args.first_tick or 0)):
        parser.error("invalid tick bounds")
    if args.presentmon:
        if len(args.paths) > 1 or not args.paths[0].name.endswith(".early.tsv"):
            parser.error("--presentmon needs exactly one .early.tsv")
        if (args.qpc_hz or 0) <= 0:
            parser.error("--presentmon requires --qpc-hz")
    elif args.pm_loss_checked or any(
            v is not None for v in (args.qpc_hz, args.pm_process, args.pm_swapchain, args.pm_columns)):
        parser.error("this option requires --presentmon")
    try:
        presents = None
        if args.presentmon:
            columns = (args.pm_columns[0], None, args.pm_columns[1]) if args.pm_columns else None
            presents = Presents(args.presentmon, args.qpc_hz, args.pm_process, args.pm_swapchain, columns,
                                args.pm_loss_checked)
        runs, cases = [], []
        for path in args.paths:
            report, found = analyze(path, *bounds, presents)
            if args.details:
                report["cases"] = found
            runs.append(report)
            cases += found
        print(json.dumps(dict(runs=runs, total=aggregate(cases, presents is not None)), indent=2))
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
