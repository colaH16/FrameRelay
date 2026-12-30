"""AC-149, AC-150, AC-152. Exercise the offline comparison with synthetic numeric rows."""
import csv
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


WINDOWS = Path(__file__).resolve().parents[1] / "windows"
CLI = WINDOWS / "compare_followup.py"
sys.path.insert(0, str(WINDOWS))
import compare_followup  # noqa: E402

FRAME, FOLLOW, GPU, PACKET = (getattr(compare_followup, n) for n in ("FRAME", "FOLLOW", "GPU", "PACKET"))
MS = 1_000_000
GUARD = 12 * MS


def due(tick):
    return 1_000 * MS + tick * 16 * MS


class Run:
    """Ticks of one run. A case is T-1, T with a first submission, and T+1 to T+4."""

    def __init__(self, on):
        self.on, self.rows = on, []

    def tick(self, outcome=1, **cells):
        t = len(self.rows)
        row = dict(stream=1, expected_tick=t, tick=t, due_ns=due(t), slot_ns=due(t),
                   actual_ns=due(t) + 1_000, skipped=0, mode=2, outcome=outcome, generation=1, copied=1, submitted_id=1000 + t, dirty_after_id=0,
                   pending_end=1, sent_id=999 + t, sent_ordinal=2 * t + 1, early_state=1, early_generation=1,
                   early_choice_id=0, tick_state=1, tick_generation=1, tick_held_before=0, tick_dequeued=1,
                   tick_choice_id=1000 + t, pre_enabled=1, pre_skip=5, pre_drain_slack_ns=GUARD + MS,
                   pre_submitted_id=0, sent_pre=0)
        if outcome == 2:
            row.update(retry_result=1)
        if self.on:
            row.update(follow_eligible=0, pre_depth=0)
        row.update(cells)
        self.rows.append(row)
        return row

    def first(self, outcome=1):
        """T: the first submission is sent and the regular poll leaves nothing."""
        t = len(self.rows)
        row = self.tick(outcome, copied=0, submitted_id=0, pending_end=0, sent_id=5000 + t, sent_pre=1,
                        tick_dequeued=0, tick_choice_id=0, pre_skip=None, pre_generation=1,
                        pre_submitted_id=5000 + t, pre_copy_slack_ns=GUARD + MS)
        if self.on:
            row.update(pre_depth=1)
        return row

    def next(self, outcome=1, skip=None, depth=None):
        """T+1 with a held candidate and enough time. skip refuses the follow-up."""
        t = len(self.rows)
        row = self.tick(outcome, early_choice_id=6000 + t, pre_skip=3)
        if self.on:
            row.update(follow_eligible=1, follow_first_tick=t - 1, follow_skip=skip,
                       pre_depth=(0 if skip else 2) if depth is None else depth)
            if not skip:
                row.update(pre_skip=None, pre_generation=1, pre_submitted_id=6000 + t)
        return row

    def case(self, outcomes=(1, 1, 1, 1), skip=None):
        self.tick()
        now, after = self.first(), self.next(outcomes[0], skip)
        for outcome in outcomes[1:]:
            self.tick(outcome)
        return now, after


class TestCompare(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)

    def table(self, name, columns, rows, footer):
        path = self.folder / name
        with path.open("w", newline="") as file:
            writer = csv.DictWriter(file, columns, delimiter="\t", extrasaction="ignore")
            writer.writeheader()
            for i, row in enumerate(rows, 1):
                writer.writerow(dict({"row": i, "lost_before": 0}, **row))
            file.write(footer)
        return path

    def save(self, name, run, footer=None, columns=None):
        return self.table(f"{name}.frames.tsv", columns or FRAME + (FOLLOW if run.on else []), run.rows,
                          f"#end\t0\t{len(run.rows)}\t0\n" if footer is None else footer)

    def call(self, *args):
        return subprocess.run([sys.executable, "-B", str(CLI), *map(str, args)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def compare(self, off, on, *args):
        done = self.call("--off", self.save("a", off), "--on", self.save("b", on), "--details", *args)
        self.assertEqual(done.returncode, 0, done.stderr)
        return json.loads(done.stdout)

    def fails(self, *args):
        done = self.call(*args)
        self.assertEqual(done.returncode, 2, done.stderr)
        self.assertEqual(done.stdout, b"")
        return done.stderr.decode()

    def pair(self, cases=1, off=(2, 1, 1, 1), on=(1, 1, 1, 1)):
        runs = Run(False), Run(True)
        for run, outcomes in zip(runs, (off, on)):
            for _ in range(cases):
                run.case(outcomes)
        return runs

    def test_names_and_numbers_of_the_sender(self):
        def source(name):
            return (WINDOWS / name).read_text(encoding="utf-8")
        for names, header in ((FRAME + FOLLOW, "frame_trace.hpp"), (GPU, "gpu_trace.hpp"),
                              (PACKET, "packet_trace.hpp")):
            written = set(re.findall(r"\w+", source(header).replace("\\t", " ")))
            for name in names:
                self.assertTrue(name in written or re.sub(r"^(tick|early)_", "", name) in written, name)
        policy = source("early_submit.hpp")
        body = re.sub(r"//.*", "", policy.split("enum class Skip {")[1].split("};")[0])
        self.assertEqual(re.findall(r"\w+", body)[1:], list(compare_followup.SKIPS.values())[1:])
        self.assertIn("guard_ns=12'000'000", policy)
        self.assertEqual(compare_followup.GUARD_NS, GUARD)

    def test_reduction(self):
        off, on = Run(False), Run(True)
        for i in range(30):
            off.case((2, 1, 1, 1))
            on.case((2, 1, 1, 1) if i < 10 else (1, 1, 1, 1), skip=17 if i < 10 else None)
        result = self.compare(off, on)
        c = result["comparison"]
        self.assertEqual((c["result"], c["undecided_because"], c["hold_because"]), ("reduction_met", [], []))
        self.assertAlmostEqual(c["t1_repeat_rate"]["relative"], -2 / 3)
        self.assertEqual(c["unknown_costs"], ["gpu", "audio"])
        # Refused follow-ups stay in the comparison.
        total = result["on"]["total"]
        self.assertEqual((total["common"]["cases"], total["followup"]), (30, {"late": 10, "submitted": 20}))
        # The run without the option says nothing about a follow-up.
        self.assertIsNone(result["off"]["total"]["followup"])
        self.assertIsNone(result["off"]["runs"][0]["followup"])

    def test_later_repeats_can_cancel_the_gain(self):
        c = self.compare(*self.pair(30, on=(1, 2, 1, 1)))["comparison"]
        self.assertEqual(c["t1_repeat_rate"]["on"], 0)
        self.assertEqual(c["t1_to_t4_repeat_ticks_per_case"]["difference"], 0)
        self.assertEqual(c["result"], "reduction_not_met")

    def test_undecided(self):
        c = self.compare(*self.pair(29))["comparison"]
        self.assertEqual((c["result"], c["undecided_because"]),
                         ("undecided", ["too_few_common_opportunities", "too_few_settled_opportunities"]))
        c = self.compare(*self.pair(30, off=(1, 1, 1, 1)))["comparison"]
        self.assertEqual((c["result"], c["undecided_because"]), ("undecided", ["no_repeats_to_reduce"]))
        self.assertIsNone(c["t1_repeat_rate"]["relative"])
        off, on = self.pair(30)
        on.rows[2].update(follow_eligible=0, follow_first_tick=None)
        self.assertEqual(self.compare(off, on)["comparison"]["undecided_because"], ["inconsistent_trace"])
        off.rows[2].update(pre_skip=5)
        self.assertEqual(self.compare(off, on)["off"]["runs"][0]["disagreements"], 1)

    def test_damaged_files(self):
        off, on = self.pair(30)
        b = self.save("b", on)
        for footer in ("", "#end\t1\t180\t0\n", "#end\t0\t180\t2\n", "#end\t0\t179\t0\n", "1\t2\n#end\t0\t180\t0\n",
                       "#end\t0\t180\t0\nextra\n"):
            done = self.call("--off", self.save("a", off, footer), "--on", b)
            result = json.loads(done.stdout)
            self.assertFalse(result["off"]["runs"][0]["complete"], footer)
            self.assertEqual(result["comparison"]["undecided_because"], ["incomplete_trace"], footer)

    def test_what_is_common(self):
        """Exclusions keep their reason. Blank and -1 are never an empty poll."""
        off, on = self.pair()
        for run, side in ((off, "off"), (on, "on")):
            now, after = run.rows[1:3]
            saved = now.copy(), after.copy()

            def look(row, change):
                for r, old in zip((now, after), saved):
                    r.clear()
                    r.update(old)
                row.update(change)
                return self.compare(off, on)[side]["runs"][0]
            for row, change, expected in (
                    (now, dict(skipped=1), "t_skipped"), (now, dict(outcome=2), "first_not_sent"),
                    (now, dict(sent_pre=0), "first_not_sent"), (now, dict(sent_id=1), "first_not_sent"),
                    (now, dict(pending_end=1), "work_left"), (now, dict(dirty_after_id=7), "work_left"),
                    (now, dict(copied=None), "unknown"), (after, dict(generation=2), "generation_changed"),
                    (after, dict(stream=2), "stream_changed"), (after, dict(lost_before=1), "log_loss"),
                    (after, dict(tick=9), "slot_skipped"), (after, dict(early_state=None), "no_early_poll"),
                    (after, dict(early_state=2), "early_poll_unusable"),
                    (after, dict(early_generation=2), "early_poll_unusable"),
                    (after, dict(early_choice_id=0), "no_candidate"), (after, dict(early_choice_id=None), "unknown"),
                    (after, dict(pre_drain_slack_ns=GUARD - 1), "no_slack"),
                    (after, dict(pre_drain_slack_ns=GUARD), None), (after, dict(pre_drain_slack_ns=GUARD + 1), None)):
                report = look(row, change)
                self.assertEqual(report["not_common"], {expected: 1} if expected else {}, change)
                self.assertEqual(report["common"]["cases"], 0 if expected else 1, change)
                self.assertEqual(report["first_empty"]["cases"], 1, change)
            for change, expected in ((dict(tick_dequeued=1), "not_empty"), (dict(tick_held_before=4), "not_empty"),
                                     (dict(tick_state=None), "unknown"), (dict(tick_state=2), "unknown"),
                                     (dict(tick_dequeued=None), "unknown"), (dict(tick_dequeued=-1), "unknown"),
                                     (dict(tick_generation=2), "unknown")):
                report = look(now, change)
                self.assertEqual((report["first_submission_polls"], report["first_empty"]["cases"]),
                                 ({expected: 1}, 0), change)
            look(now, {})

    def test_depth(self):
        """A follow-up is never counted as a first submission. An unknown depth is reported."""
        off, on = self.pair()
        on.rows[2].update(tick_dequeued=0, tick_choice_id=0)  # The follow-up also finds an empty poll.
        report = self.compare(off, on)["on"]["runs"][0]
        self.assertEqual(report["first_submission_polls"], {"empty": 1})
        on.rows[1].update(pre_depth=None)
        report = self.compare(off, on)["on"]["runs"][0]
        self.assertEqual((report["first_submissions_with_unknown_depth"], report["first_empty"]["cases"]), (1, 0))
        on.rows[1].update(pre_depth=3)
        self.assertEqual(self.compare(off, on)["on"]["runs"][0]["depth_errors"], 1)

    def test_failure_after_queueing(self):
        off, on = Run(False), Run(True)
        off.case()
        on.tick()
        on.first()
        on.next(2, skip=15, depth=2)
        self.assertEqual(self.compare(off, on)["on"]["total"]["followup"], {"invalid_after_queueing": 1})

    def test_repeats_after_t(self):
        """Overlapping cases count each repeated tick once."""
        off, on = self.pair()
        off.rows.clear()
        off.tick()
        off.first()
        off.next(2)
        off.first()
        off.next(2)
        for outcome in (2, 1, 1):
            off.tick(outcome)
        spans = self.compare(off, on)["off"]["total"]["common"]["t1_to_t4"]
        self.assertEqual((spans["settled"], spans["repeats"], spans["distinct_repeat_ticks"]), (2, 5, 3))
        self.assertEqual((spans["first_repeat"], spans["longest_run"]), ({"T+1": 2}, {"2": 2}))
        self.assertEqual(spans["repeating_at_t4"], 1)

    def test_unsettled(self):
        off, on = self.pair()
        off.rows[4].update(generation=2)
        common = self.compare(off, on)["off"]["total"]["common"]
        self.assertEqual((common["t1"]["known"], common["t1_to_t4"]["settled"], common["unsettled"]),
                         (1, 0, {"generation_changed": 1}))
        off.rows[4].update(generation=1, outcome=10)
        self.assertEqual(self.compare(off, on)["off"]["total"]["common"]["unsettled"], {"not_sent": 1})
        del off.rows[4:]
        self.assertEqual(self.compare(off, on)["off"]["total"]["common"]["unsettled"], {"boundary": 1})

    def test_whole_run(self):
        off, on = self.pair()
        for result in (1, 2, 3, None):
            off.tick(2, retry_result=result)
        off.tick(4)
        off.tick(skipped=2)
        whole = self.compare(off, on)["off"]["total"]["whole"]
        self.assertEqual({n: whole[n] for n in ("slots", "fresh", "repeats", "missed", "other")},
                         dict(slots=14, fresh=6, repeats=5, missed=2, other=1))
        self.assertEqual([whole[n] for n in ("repeats_without_older_job", "repeats_with_unfinished_job",
                                             "repeats_unclassified")], [2, 2, 1])

    def test_selection(self):
        """The end is excluded. QPC ticks and nanoseconds select the same rows."""
        a, b = (self.save(name, run) for name, run in zip("ab", self.pair(2)))
        for begin, extra in ((due(0), ()), (due(0) // 100, ("--qpc-hz", "10000000"))):
            for seconds, slots, unsettled in (("0.096", 6, {}), ("0.080", 5, {"boundary": 1})):
                done = self.call("--off", a, begin, "--on", b, begin, "--seconds", seconds, *extra)
                total = json.loads(done.stdout)["off"]["total"]
                self.assertEqual((total["whole"]["slots"], total["common"]["unsettled"]), (slots, unsettled))
        result = json.loads(self.call("--off", a, due(0), "--on", b, due(0)).stdout)
        self.assertFalse(result["off"]["runs"][0]["covers_selection"])
        self.assertIn("selection_not_covered", result["comparison"]["undecided_because"])

    def test_missed_slots_at_an_edge(self):
        """Slots 4 and 5 are missed and the row expected at 4 executes tick 6."""
        off, on = self.pair(2)
        for i, row in enumerate(off.rows[4:], 4):
            row.update(expected_tick=i + 2, tick=i + 2, due_ns=due(i + 2), slot_ns=due(i + 2))
        off.rows[4].update(expected_tick=4, due_ns=due(4), skipped=2)
        a, b = self.save("a", off), self.save("b", on)

        def select(first, last):
            return ("--off", a, due(first), "--on", b, due(0), "--seconds", f"{(last - first) * 0.016:.3f}")
        for first, last, slots, missed in ((0, 7, 7, 2), (0, 4, 4, 0), (4, 7, 3, 2), (7, 9, 2, 0)):
            done = self.call(*select(first, last))
            self.assertEqual(done.returncode, 0, done.stderr)
            whole = json.loads(done.stdout)["off"]["total"]["whole"]
            self.assertEqual((whole["slots"], whole["missed"]), (slots, missed))
        for first, last, edge in ((5, 9, "start"), (6, 9, "start"), (0, 5, "end"), (0, 6, "end")):
            self.assertIn(f"the {edge} of the selection falls into missed slots", self.fails(*select(first, last)))
        off.rows[4].update(slot_ns=None)
        self.save("a", off)
        self.assertIn("no scheduled time", self.fails(*select(0, 7)))

    def test_rows_lost_at_the_end_of_the_selection(self):
        off, on = self.pair(2)
        off.rows[6].update(lost_before=1)
        a, b = self.save("a", off), self.save("b", on)
        for seconds, lost in (("0.096", 1), ("0.080", 0)):
            result = json.loads(self.call("--off", a, due(0), "--on", b, due(0), "--seconds", seconds).stdout)
            self.assertEqual(result["off"]["runs"][0]["lost_before"], lost)
            self.assertEqual("incomplete_trace" in result["comparison"]["undecided_because"], bool(lost))

    def test_audio_in_the_selection(self):
        """Audio is selected by its own time and compared within its stream."""
        off, _ = self.pair()
        path, packets = self.save("a", off), []
        for at, kind, stream in ((-9, 2, 1), (1, 2, 1), (3, 1, 1), (5, 2, 2), (11, 2, 1), (17, 2, 2), (19, 1, 1),
                                 (21, 2, 1), (30, 2, 1)):
            packets.append(dict(stream=stream, ordinal=len(packets) + 1, kind=kind, sequence=0,
                                start_ns=due(0) + at * MS))

        def audio():
            self.table("a.packets.tsv", PACKET, packets, "#end\t0\n")
            return compare_followup.costs(path, off.rows[:2], due(0), due(0) + 30 * MS)[0]["audio"]
        self.assertEqual(audio(), [10 * MS, 12 * MS, 10 * MS])
        packets[4].update(start_ns=None)
        self.assertIsNone(audio())

    def test_ticks_that_cannot_support_a_result(self):
        off, on = self.pair(31)
        self.assertEqual(self.compare(off, on)["comparison"]["result"], "reduction_met")
        for run in (off, on):
            run.rows[4].update(outcome=10)
            c = self.compare(off, on)["comparison"]
            self.assertEqual((c["result"], c["undecided_because"]), ("undecided", ["not_sent_after_opportunity"]))
            run.rows[4].update(outcome=1)
            for mode in (0, 1, None):
                run.rows[0].update(mode=mode)
                c = self.compare(off, on)["comparison"]
                self.assertEqual((c["result"], c["undecided_because"]), ("undecided", ["not_only_wgc"]), mode)
            run.rows[0].update(mode=2)

    def test_same_file_name_in_two_folders(self):
        off, on = self.pair(15)
        for name in "xy":
            (self.folder / name).mkdir()
        done = self.call("--off", self.save("x/a", off), "--off", self.save("y/a", off),
                         "--on", self.save("x/b", on), "--on", self.save("y/b", on))
        spans = json.loads(done.stdout)["off"]["total"]["common"]["t1_to_t4"]
        self.assertEqual((spans["repeats"], spans["distinct_repeat_ticks"]), (30, 30))

    def test_costs(self):
        off, on = self.pair(30)
        for name, run, gpu_ns, gap in (("a", off, 10 * MS, 0), ("b", on, 11 * MS, 1_000)):
            events, packets = [], []
            for t in range(len(run.rows)):
                events += [dict(kind=2, generation=1, job=t + 1, begin_qpc_ns=due(t), end_qpc_ns=due(t) + 1),
                           dict(kind=5, generation=1, job=t + 1, result=1, end_qpc_ns=due(t) + gpu_ns)]
                packets += [dict(stream=1, ordinal=2 * t + 1, kind=1, sequence=t, start_ns=due(t)),
                            dict(stream=1, ordinal=2 * t + 2, kind=2, sequence=t, start_ns=t * (16 * MS + gap))]
            events[1].update(result=3, end_qpc_ns=None)  # Never observed, and not a duration.
            self.table(f"{name}.gpu.tsv", ["row", "lost_before", *GPU], events, f"#end\t0\t{len(events)}\t0\n")
            self.table(f"{name}.packets.tsv", PACKET, packets, "#end\t0\n")
        result = self.compare(off, on)
        report, c = result["on"]["runs"][0], result["comparison"]
        self.assertEqual((report["gpu_jobs"], report["gpu_unobserved"], report["packets_missing"]), (180, 1, 0))
        self.assertEqual(report["p99_ns"], dict(late=1_000, gpu=11 * MS, audio=16 * MS + 1_000))
        self.assertEqual((c["result"], c["hold_because"], c["unknown_costs"]), ("reduction_met", ["gpu"], []))
        # A zero baseline has no ratio.
        for row in off.rows:
            row.update(actual_ns=row["due_ns"])
        c = self.compare(off, on)["comparison"]
        self.assertEqual((c["p99_ns"]["late"]["difference"], c["unknown_costs"]), (1_000, ["late"]))
        # Damaged side files give unknown, never zero.
        self.table("b.gpu.tsv", ["row", "lost_before", *GPU], [], "")
        self.table("b.packets.tsv", PACKET, [], "#end\t3\n")
        result = self.compare(off, on)
        self.assertEqual(result["comparison"]["unknown_costs"], ["late", "gpu", "audio"])
        self.assertIsNone(result["on"]["runs"][0]["packets_missing"])

    def test_several_runs(self):
        off, on = self.pair(15)
        paths = [self.save(name, run) for name, run in (("a", off), ("b", on), ("c", on), ("d", off))]
        done = self.call("--off", paths[0], "--on", paths[1], "--on", paths[2], "--off", paths[3])
        result = json.loads(done.stdout)
        self.assertEqual([r["run"] for r in result["off"]["runs"]], ["a.frames.tsv", "d.frames.tsv"])
        self.assertEqual(result["comparison"]["result"], "reduction_met")
        # The same tick numbers in another run are other ticks.
        self.assertEqual(result["off"]["total"]["common"]["t1_to_t4"]["distinct_repeat_ticks"], 30)

    def test_refused_input(self):
        off, on = self.pair()
        a, b = self.save("a", off), self.save("b", on)
        self.assertIn("given as --off", self.fails("--off", b, "--on", self.save("c", on)))
        self.assertIn("given as --on", self.fails("--off", a, "--on", self.save("c", off)))
        self.assertIn("twice", self.fails("--off", a, "--on", b, "--on", b))
        self.assertIn("every run", self.fails("--off", a, due(0), "--on", b))
        self.assertIn("expected FILE", self.fails("--off", a, "soon", "--on", b))
        self.assertIn("no ticks", self.fails("--off", a, 1, "--on", b, 1, "--seconds", "0.1"))
        self.fails("--off", a)
        self.fails("--off", a, "--on", self.folder / "absent.frames.tsv")
        partial = self.save("c", on, columns=FRAME + FOLLOW[:2])
        self.assertIn("missing column follow_skip", self.fails("--off", a, "--on", partial))
        self.assertIn("missing column sent_pre", self.fails("--off", self.save("c", off, columns=FRAME[:-1]), "--on", b))
        for enabled in (0, None, -1):
            off.rows[0].update(pre_enabled=enabled)
            self.assertIn("was off", self.fails("--off", self.save("a", off), "--on", b))
        off.rows[0].update(pre_enabled=1)
        self.save("a", off)
        (self.folder / "a.early.tsv").write_text("")
        self.assertIn("early window", self.fails("--off", a, "--on", b))


if __name__ == "__main__":
    unittest.main()
