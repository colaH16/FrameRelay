"""AC-136, AC-138, AC-141, AC-142. Exercise the offline command with synthetic numeric rows."""
import csv
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


WINDOWS = Path(__file__).resolve().parents[1] / "windows"
CLI = WINDOWS / "analyze_early.py"
sys.path.insert(0, str(WINDOWS))
import analyze_early  # noqa: E402

FRAME, EARLY, GPU = analyze_early.FRAME, analyze_early.EARLY, analyze_early.GPU
MS = 1_000_000


def slot(tick):
    return 1_000 * MS + tick * 16 * MS


def write(path, columns, rows, status=0, lost=0, footer=True):
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, columns, delimiter="\t")
        writer.writeheader()
        for i, row in enumerate(rows, 1):
            writer.writerow(dict({"row": i, "lost_before": 0}, **row))
        if footer:
            file.write(f"#end\t{status}\t{len(rows)}\t{lost}\n")


class TestEarly(unittest.TestCase):
    """Blocks of six ticks. The wait of the third tick (T) submits early."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.frames, self.windows, self.gpu = [], [], []
        self.last = 0

    def drain(self, prefix, held=0, taken=0):
        first = self.last + 1 if taken else None
        self.last += taken
        return {prefix + "state": 1, prefix + "generation": 1, prefix + "held_before": held,
                prefix + "first_id": first, prefix + "last_id": self.last if taken else None,
                prefix + "dequeued": taken, prefix + "replaced": max(0, taken - (not held)),
                prefix + "limit": 0, prefix + "choice_id": self.last if taken else held}

    def tick(self, regular=1, early=None, **cells):
        t = len(self.frames)
        row = dict(stream=1, expected_tick=t, tick=t, slot_ns=slot(t), outcome=1, generation=1,
                   copied=0, submitted_id=0, pending_before=1, pending_end=0, collected_id=0, sent_id=0,
                   sent_pre=0)
        if early is not None:
            row.update(self.drain("early_", taken=early))
        row.update(self.drain("tick_", held=row.get("early_choice_id", 0), taken=regular))
        if row["tick_choice_id"]:
            row.update(copied=1, submitted_id=row["tick_choice_id"], pending_end=1,
                       selected_state=1, selected_schedule_ns=-2 * MS)
        row.update(cells)
        self.frames.append(row)
        return row

    def case(self, empty):
        """An empty regular poll followed by a repeat, or a regular submission as the control."""
        self.tick()
        self.tick(regular=0)
        self.last += 1
        pre, job = self.last, 1000 + self.last
        t = len(self.frames)
        now = self.tick(regular=0 if empty else 1, pre_generation=1, pre_submitted_id=pre, pre_job=job,
                        sent_id=pre, sent_pre=1)
        after = self.tick(regular=0, early=1)
        if empty:
            after.update(outcome=2, retry_result=1, pending_before=0, sent_id=pre, sent_pre=1)
        else:
            after.update(sent_id=now["submitted_id"])
        self.tick()
        self.tick()
        due, following = slot(t), slot(t + 1)
        w = dict(stream=1, generation=1, submit_tick=t, end_reason=1, begin_qpc_ns=due - 13 * MS,
                 submit_end_qpc_ns=due - 12 * MS, source_id=pre, source_stamp_ns=due - 15 * MS,
                 next_wait_result=2, next_early_reason=7,
                 callbacks=2, callbacks_missing=0, callbacks_omitted=0,
                 callback1_qpc_ns=due - 12 * MS - 500, callback2_qpc_ns=following - 11 * MS)
        for prefix, row, drain, begin in (("t_", now, "tick_", due + 100_000),
                                          ("next_early_", after, "early_", following - 10 * MS),
                                          ("next_", after, "tick_", following + 100_000)):
            w.update({prefix + name: row[drain + name]
                      for name in ("state", "first_id", "last_id", "dequeued", "limit", "choice_id")})
            w.update({prefix + "tick": row["tick"], prefix + "begin_qpc_ns": begin,
                      prefix + "end_qpc_ns": begin + 50_000})
        w["close_qpc_ns"] = w["next_end_qpc_ns"]
        source = after if empty else now
        w.update(first_id=source["early_first_id" if empty else "tick_first_id"], first_poll=2 if empty else 1,
                 first_stamp_ns=slot(source["tick"]) - 2 * MS if not empty else following - 12 * MS,
                 first_stamp_from=1)
        if not empty:
            w.update(callback2_qpc_ns=due - 3 * MS)
        self.windows.append(w)
        self.gpu += [dict(kind=2, generation=1, job=job, begin_qpc_ns=due - 13 * MS, end_qpc_ns=due - 12 * MS),
                     dict(kind=5, generation=1, job=job, result=1, end_qpc_ns=due - 7 * MS),
                     dict(kind=3, generation=1, job=job, result=1, **{"pass": 1})]
        return now, after, w

    def run_cli(self, *args, name="sample.run", baseline=False, files=None, early=None, frames=None):
        write(self.folder / f"{name}.frames.tsv", FRAME, self.frames, **(frames or {}))
        write(self.folder / f"{name}.gpu.tsv", GPU, self.gpu)
        write(self.folder / f"{name}.early.tsv", EARLY, self.windows, **(early or {}))
        paths = files or [self.folder / f"{name}.{'frames' if baseline else 'early'}.tsv"]
        return json.loads(subprocess.check_output(
            [sys.executable, "-B", str(CLI), *map(str, paths), "--details", *args]))

    def one(self, *args, **options):
        result = self.run_cli(*args, **options)
        return result["runs"][0]["cases"][0]

    def fails(self, *args):
        done = subprocess.run([sys.executable, "-B", str(CLI), *map(str, args)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(done.returncode, 2, done.stderr)
        self.assertEqual(done.stdout, b"")
        return done.stderr.decode()

    def test_columns_exist_in_the_sender(self):
        for names, header in ((FRAME, "frame_trace.hpp"), (EARLY, "early_window_trace.hpp"), (GPU, "gpu_trace.hpp")):
            written = set(re.findall(r'"(\w+)"', (WINDOWS / header).read_text(encoding="utf-8")))
            for name in names:
                bare = re.sub(r"^(next_early|tick|early|next|t)_", "", name)
                self.assertTrue(name in written or bare in written, name)

    def test_25_cases_with_controls(self):
        """7 empty polls and 18 regular submissions, with and without the new file."""
        for i in range(25):
            self.case(empty=i % 4 == 1 or i == 24)
        for baseline in (False, True):
            result = self.run_cli(baseline=baseline)["total"]
            self.assertEqual(result["early_submissions"], 25)
            empty, control = result["polls"]["empty"], result["polls"]["regular_submit"]
            self.assertEqual((empty["cases"], control["cases"]), (7, 18))
            self.assertEqual(empty["outcomes"]["T"], {"fresh": 7})
            self.assertEqual(empty["outcomes"]["T+1"], {"repeat": 7})
            self.assertEqual(empty["next_repeat_state"], {"no_prior": 7})
            self.assertEqual(control["outcomes"]["T+1"], {"fresh": 18})
            self.assertEqual(empty["early_image"], {"sent_t": 7})
            self.assertEqual(empty["first_source"], {"next_early": 7})
            self.assertEqual(control["first_source"], {"t": 18})
            self.assertEqual(result["empty"], 7)
            # Without callback data nothing is said about callbacks.
            self.assertEqual(result["observed_empty"], 0 if baseline else 7)
            self.assertEqual(result["judgement"], "hold" if baseline else "describe_only")
            after = empty["callbacks"]["after_t"]
            self.assertEqual((after["some"], after["unknown"]), (0, 7) if baseline else (7, 0))
        self.assertEqual(self.run_cli()["total"]["polls"]["empty"]["collected_by"], {"pass_1": 7})

    def test_spans_and_first_source(self):
        _, _, w = self.case(True)
        c = self.one()
        self.assertEqual([c["callbacks"][n] for n in ("during_submit", "before_t", "during_t", "after_t",
                         "t_to_next_early", "during_next_early", "to_next", "during_next")],
                         [1, 0, 0, 1, 1, 0, 0, 0])
        self.assertEqual(c["callbacks"]["first_after_t_ns"], w["callback2_qpc_ns"] - w["t_end_qpc_ns"])
        source = c["first_source"]
        self.assertEqual((source["poll"], source["stamp"], source["stamp_against_t"]), ("next_early", "valid", "after"))
        self.assertEqual(source["acquired_until_ns"], w["next_early_end_qpc_ns"])
        self.assertEqual((c["next_early"], c["gpu"]["fence"]), ("dequeued", "before"))
        for stamp, expected in ((w["t_begin_qpc_ns"] - 5 * MS, "before"), (w["t_begin_qpc_ns"] + 25_000, "during"),
                                (w["t_begin_qpc_ns"], "unknown"), (w["t_end_qpc_ns"] + 99, "unknown")):
            w["first_stamp_ns"] = stamp
            self.assertEqual(self.one()["first_source"]["stamp_against_t"], expected)

    def test_ties_leave_only_their_spans_unknown(self):
        _, _, w = self.case(True)
        w["callback2_qpc_ns"] = w["t_begin_qpc_ns"]
        calls = self.one()["callbacks"]
        self.assertEqual([calls[n] for n in ("during_submit", "before_t", "during_t", "after_t")], [1, None, None, 0])
        w["callback1_qpc_ns"] = w["callback2_qpc_ns"] = w["t_end_qpc_ns"] + 5
        calls = self.one()["callbacks"]
        self.assertEqual([calls[n] for n in ("before_t", "during_t", "after_t", "first_after_t_ns")], [0, 0, None, None])

    def test_unknown_callbacks_and_times(self):
        """Zero, blank and -1 stay different. Losses never become zero callbacks."""
        original = self.case(True)[2].copy()
        for change in (dict(callbacks=-1, callback1_qpc_ns=None, callback2_qpc_ns=None, callbacks_missing=None),
                       dict(callbacks=3, callbacks_missing=1), dict(callbacks=3, callbacks_omitted=1),
                       dict(callbacks=3), dict(callback1_qpc_ns=0)):
            self.windows[0] = dict(original, **change)
            result = self.run_cli()
            self.assertIsNone(result["runs"][0]["cases"][0]["callbacks"], change)
            self.assertEqual(result["total"]["polls"]["empty"]["callbacks"]["after_t"]["unknown"], 1)
        self.windows[0] = dict(original, callbacks=0, callback1_qpc_ns=None, callback2_qpc_ns=None)
        self.assertEqual(self.one()["callbacks"]["after_t"], 0)
        for stamp, expected in ((None, "not_recorded"), (0, "invalid"), (-1, "invalid"),
                                (original["next_early_end_qpc_ns"] + 1, "invalid")):
            self.windows[0] = dict(original, first_stamp_ns=stamp)
            source = self.one()["first_source"]
            self.assertEqual((source["stamp"], source["stamp_against_t"]), (expected, "unknown"))
        self.windows[0] = dict(original, t_end_qpc_ns=original["t_begin_qpc_ns"])
        self.assertEqual(self.one()["observation"], "invalid_times")
        self.windows[0] = dict(original, first_id=None, first_poll=None, first_stamp_ns=None)
        self.assertEqual(self.one()["first_source"]["poll"], "none")

    def test_replaced_first_frame(self):
        """The old files have no time for a replaced frame. The new one does."""
        now, after, w = self.case(False)
        now.update(tick_dequeued=2, tick_replaced=1, tick_first_id=now["tick_choice_id"] - 1)
        w.update(t_dequeued=2, t_first_id=now["tick_first_id"], first_id=now["tick_first_id"], first_stamp_from=2)
        c = self.one()
        self.assertEqual((c["flags"], c["first_source"]["stamp"]), (["replaced", "readback_pending"], "valid"))
        c = self.one(baseline=True)
        self.assertEqual((c["observation"], c["first_source"]["poll"], c["first_source"]["stamp"]),
                         ("not_traced", "t", "not_recorded"))
        self.assertIsNone(c["callbacks"])
        now.update(tick_dequeued=1, tick_replaced=0, tick_first_id=now["tick_choice_id"])
        c = self.one(baseline=True)
        self.assertEqual(c["first_source"]["stamp_ns"], now["slot_ns"] - 2 * MS)

    def test_poll_classes(self):
        now, _, _ = self.case(False)
        original = now.copy()
        blank = {name: None for name in now if name.startswith("tick_")}
        for change, expected in ((blank, "poll_skipped"), (dict(tick_state=2, tick_choice_id=None), "poll_failed"),
                                 (dict(submitted_id=0), "copied_not_submitted"),
                                 (dict(submitted_id=0, copied=0), "chosen_not_copied"),
                                 (dict(submitted_id=None), "unknown"), (dict(tick_generation=2), "unknown"),
                                 (dict(submitted_id=999), "unknown"), (dict(tick_dequeued=-1), "unknown"),
                                 (dict(tick_dequeued=0, tick_held_before=original["tick_choice_id"]), "regular_submit")):
            now.clear()
            now.update(original, **change)
            c = self.one(baseline=True)
            self.assertEqual(c["poll"], expected, change)
        self.assertIn("held", c["flags"])

    def test_wait_reasons(self):
        now, after, w = self.case(True)
        after.update({name: None for name in after if name.startswith("early_")})
        after.update(tick_dequeued=1, tick_held_before=0, tick_first_id=after["tick_choice_id"])
        w.update({"next_early_" + name: None for name in analyze_early.POLL})
        w.update(next_early_reason=5, next_wait_result=1, next_dequeued=1,
                 next_first_id=after["tick_choice_id"], first_poll=3)
        c = self.one()
        self.assertEqual((c["observation"], c["next_early"], c["first_source"]["poll"]),
                         ("observed", "skipped_timer", "next"))
        self.assertNotIn("t_to_next_early", c["callbacks"])
        self.assertEqual(c["callbacks"]["to_next"], 1)

    def test_windows_that_do_not_belong(self):
        now, _, w = self.case(True)
        original = w.copy()
        for change, expected in ((dict(source_id=99), "mismatch"), (dict(t_choice_id=99), "mismatch"),
                                 (dict(next_tick=99), "mismatch"), (dict(generation=2), "not_recorded"),
                                 (dict(submit_tick=99), "not_recorded"), (dict(stream=2), "not_recorded"),
                                 (dict(end_reason=4), "ended_early"), (dict(end_reason=3), "ended_early")):
            self.windows[0] = dict(original, **change)
            result = self.run_cli()["runs"][0]
            c = result["cases"][0]
            self.assertEqual((c["observation"], c["callbacks"]), (expected, None), change)
            self.assertEqual(c["poll"], "empty")  # The old files still tell this.
            self.assertEqual((result["empty"], result["observed_empty"], result["judgement"]), (1, 0, "hold"))
            self.assertEqual(result["early"]["windows_without_submission_row"], expected == "not_recorded")
        self.windows[:] = [original, original.copy()]
        self.assertEqual(self.one()["observation"], "mismatch")

    def assert_no_window(self, expected, **options):
        result = self.run_cli(**options)["runs"][0]
        c = result["cases"][0]
        self.assertEqual((c["observation"], c["callbacks"], c["next_early"], c["first_source"]["poll"]),
                         (expected, None, "unknown", "unknown"))
        self.assertEqual((result["observed_empty"], result["known_callback_empty"]), (0, 0))
        return c

    def test_completed_window_needs_both_ticks(self):
        now, after, w = self.case(True)
        saved = now.copy(), after.copy(), w.copy()

        def restore():
            for row, old in zip((now, after, w), saved):
                row.clear()
                row.update(old)
        # T+1 was skipped and the second regular poll belongs to T+2.
        after.update(tick=after["tick"] + 1)
        w.update(next_tick=after["tick"])
        self.assert_no_window("next_unlinked")
        w.update(end_reason=4)  # The reason for an early end stays visible.
        self.assertEqual(self.assert_no_window("ended_early")["end_reason"], "capture_closed")
        for change in (dict(generation=2), dict(stream=2), dict(expected_tick=0)):
            restore()
            after.update(change)
            self.assert_no_window("next_unlinked")
        restore()
        now.update(expected_tick=1)
        w.update(submit_tick=1)
        self.assert_no_window("tick_skipped")
        restore()
        now.update(generation=2)
        self.assert_no_window("mismatch")
        restore()
        del self.frames[3:]  # The frame trace ends with T.
        self.assert_no_window("next_unlinked")

    def test_blank_state_is_not_zero(self):
        _, after, w = self.case(True)
        saved = w.copy()
        for change in (dict(next_early_state=None), dict(next_early_state=0), dict(t_state=None),
                       dict(next_state=None), dict(t_dequeued=None), dict(next_early_first_id=99)):
            w.clear()
            w.update(saved, **change)
            self.assert_no_window("mismatch")
        w.clear()
        w.update(saved)
        after.update({name: None for name in after if name.startswith("early_")})
        self.assert_no_window("mismatch")

    def test_window_times_agree(self):
        _, _, w = self.case(True)
        saved = w.copy()
        for change in (dict(close_qpc_ns=saved["close_qpc_ns"] + 1), dict(close_qpc_ns=None),
                       dict(next_end_qpc_ns=None), dict(begin_qpc_ns=0), dict(t_begin_qpc_ns=-1),
                       dict(next_early_begin_qpc_ns=None)):
            w.clear()
            w.update(saved, **change)
            self.assert_no_window("invalid_times")

    def test_unknown_callbacks_do_not_reach_the_minimum(self):
        for _ in range(5):
            self.case(True)
        self.windows[0].update(callbacks=0, callback1_qpc_ns=None, callback2_qpc_ns=None)
        total = self.run_cli()["total"]
        self.assertEqual((total["known_callback_empty"], total["judgement"]), (5, "describe_only"))
        w = self.windows[4]
        saved = w.copy()
        for change in (dict(callbacks=3, callbacks_missing=1), dict(callbacks=3, callbacks_omitted=1),
                       dict(callback2_qpc_ns=w["t_begin_qpc_ns"]), dict(callback2_qpc_ns=w["t_end_qpc_ns"]),
                       dict(callback2_qpc_ns=w["close_qpc_ns"])):
            w.clear()
            w.update(saved, **change)
            total = self.run_cli()["total"]
            self.assertEqual((total["observed_empty"], total["known_callback_empty"], total["judgement"]),
                             (5, 4, "hold"), change)
            self.assertEqual(total["polls"]["empty"]["known_callback_windows"], 4)

    def test_incomplete_files(self):
        self.case(True)
        self.case(True)
        for options in (dict(footer=False), dict(status=2, lost=1)):
            result = self.run_cli(early=options)["runs"][0]
            self.assertFalse(result["early"]["usable"])
            self.assertEqual({c["observation"] for c in result["cases"]}, {"file_incomplete"})
        # At the limit the rows before it stay valid and the later ones are unknown.
        dropped = self.windows.pop()
        result = self.run_cli(early=dict(status=1, lost=1))["runs"][0]
        self.assertFalse(result["early"]["complete"])
        self.assertEqual([c["observation"] for c in result["cases"]], ["observed", "not_recorded"])
        self.windows.append(dict(dropped, lost_before=1))
        self.assertEqual(self.one()["observation"], "file_incomplete")
        self.windows[-1] = dropped
        for options in (dict(footer=False), dict(status=1, lost=1), dict(lost=1)):
            c = self.one(frames=options)
            self.assertEqual((c["poll"], c["observation"], c["ticks"]["T+1"]), ("unknown", "file_incomplete", None))

    def test_never_bridges_ticks(self):
        now, after, _ = self.case(True)
        after.update(generation=2)
        c = self.one(baseline=True)
        self.assertEqual([c["ticks"][n] is None for n in ("T-1", "T", "T+1", "T+2", "T+3")],
                         [False, False, True, True, True])
        self.assertEqual((c["first_source"]["poll"], c["poll"]), ("unknown", "empty"))
        after.update(generation=1)
        self.frames[4].update(tick=5)  # A skipped slot after T+1.
        c = self.one(baseline=True)
        self.assertEqual([c["ticks"][n] is None for n in ("T+1", "T+2", "T+3")], [False, True, True])

    def test_early_image_and_gpu(self):
        now, after, _ = self.case(False)
        pre = now["pre_submitted_id"]
        now.update(sent_id=1, pre_discarded_id=pre)
        self.gpu[2] = dict(kind=4, generation=1, job=now["pre_job"], result=1)
        self.gpu[1].update(result=3, end_qpc_ns=None)
        c = self.one()
        self.assertEqual((c["early_image"], c["gpu"]["fence"], c["gpu"]["collected_by"]),
                         ("superseded", "unobserved", "discarded"))
        now.update(pre_discarded_id=None, sent_pre=0)
        after.update(sent_id=pre)
        self.assertEqual(self.one()["early_image"], "unknown")  # Not marked as early work.
        after.update(sent_pre=1)
        self.assertEqual(self.one()["early_image"], "sent_t+1")
        now.update(pre_generation=2)  # The same ID in another generation.
        self.assertEqual(self.one()["early_image"], "unknown")
        now.update(pre_generation=1)
        self.gpu.append(self.gpu[0].copy())  # An ambiguous job.
        self.assertEqual(self.one()["gpu"]["fence"], "unknown")

    def presentmon(self, presents, header="ProcessID,SwapChainAddress,QPCTime,msUntilDisplayed", hz=10_000_000):
        path = self.folder / "pm.csv"
        lines = [f"7,0x1,{ns * hz // 1_000_000_000},{shown}" for ns, shown in presents]
        path.write_text("\n".join([header, *lines]) + "\n")
        return ("--presentmon", str(path), "--qpc-hz", str(hz))

    def test_presents_and_displays(self):
        _, _, w = self.case(True)
        far = [(slot(0) - 500 * MS, "1.0"), (slot(30), "1.0")]
        # Called before the poll and displayed after it, then called after it.
        near = [(w["t_begin_qpc_ns"] - 2 * MS, "4.0"), (w["t_end_qpc_ns"] + 1 * MS, "2.5")]
        args = self.presentmon([far[0], *near, far[1]])
        c = self.one(*args)  # Lost events were not ruled out, so there is no zero.
        self.assertEqual([c["presents"][n] for n in ("before_t", "during_t", "after_t")], [1, None, 1])
        self.assertEqual([c["displays"][n] for n in ("before_t", "during_t", "after_t")], [None, None, 2])
        c = self.one(*args, "--pm-loss-checked")
        self.assertEqual([c["presents"][n] for n in ("before_t", "during_t", "after_t")], [1, 0, 1])
        self.assertEqual([c["displays"][n] for n in ("before_t", "during_t", "after_t")], [0, 0, 2])
        for missing in ("NA", "", "0"):
            c = self.one(*self.presentmon([far[0], near[0], (near[1][0], missing), far[1]]))
            self.assertEqual(c["presents"]["after_t"], 1)
            self.assertIsNone(c["displays"])
        c = self.one(*self.presentmon([far[0], *near]))  # Does not cover the window.
        self.assertEqual((c["presents"], c["displays"]), (None, None))
        # Another counter frequency gives the same clock.
        c = self.one(*self.presentmon([far[0], *near, far[1]], hz=1_000_000_000))
        self.assertEqual(c["presents"]["before_t"], 1)
        renamed = self.presentmon([far[0], *near, far[1]], header="ProcessID,SwapChainAddress,start,shown")
        early = self.folder / "sample.run.early.tsv"
        self.assertIn("QPC", self.fails(early, *renamed))
        self.assertEqual(self.one(*renamed, "--pm-columns", "start", "shown")["presents"]["after_t"], 1)

    def test_present_rows_shorter_than_the_header(self):
        """26 names, but the rows end with the 20th cell, QPCTime."""
        _, _, w = self.case(True)
        names = ["ProcessID", "SwapChainAddress", "msUntilDisplayed", *(f"c{i}" for i in range(4, 20)),
                 "QPCTime", *(f"c{i}" for i in range(21, 27))]
        self.assertEqual((len(names), names.index("QPCTime")), (26, 19))
        times = (slot(0) - 500 * MS, w["t_end_qpc_ns"] + MS, slot(30))
        path = self.folder / "pm.csv"
        for last, displays in (("QPCTime", 1), ("msUntilDisplayed", None)):
            header = names[:]
            if last != "QPCTime":  # The display column is past the end of the rows.
                header[2], header[25] = header[25], header[2]
            rows = [",".join(["7", "0x1", "2.0", *["0"] * 16, str(t // 100)]) for t in times]
            path.write_text("\n".join([",".join(header), *rows]) + "\n")
            c = self.one("--presentmon", str(path), "--qpc-hz", "10000000")
            self.assertEqual(c["presents"]["after_t"], 1)
            self.assertEqual(c["displays"] and c["displays"]["after_t"], displays)

    def test_present_sources(self):
        self.case(True)
        self.run_cli()
        early = self.folder / "sample.run.early.tsv"
        args = self.presentmon([(slot(0) - 500 * MS, 1), (slot(30), 1)])
        path = Path(args[1])
        path.write_text(path.read_text() + f"8,0x2,{slot(3) // 100},1\n")
        self.assertIn("several", self.fails(early, *args))
        self.assertIsNotNone(self.one(*args, "--pm-process", "7", "--pm-swapchain", "0x1")["presents"])
        self.assertIn("no matching", self.fails(early, *args, "--pm-process", "9"))
        self.assertIn("qpc-hz", self.fails(early, *args[:2]))
        self.assertIn("exactly one", self.fails(self.folder / "sample.run.frames.tsv", *args))

    def test_selection_and_runs(self):
        for _ in range(3):
            self.case(True)
        result = self.run_cli("--stream", "1", "--first-tick", "8", "--last-tick", "8")
        self.assertEqual([c["tick"] for c in result["runs"][0]["cases"]], [8])
        self.assertEqual(result["runs"][0]["early"]["windows_without_submission_row"], 0)
        self.run_cli(name="other.run")
        files = [self.folder / f"{name}.run.early.tsv" for name in ("sample", "other")]
        result = self.run_cli(files=files)
        self.assertEqual([r["judgement"] for r in result["runs"]], ["hold", "hold"])
        self.assertEqual((result["total"]["observed_empty"], result["total"]["judgement"]), (6, "describe_only"))
        self.fails(files[0], files[0])
        self.fails(files[0], self.folder / "sample.run.frames.tsv")
        self.fails(*files, "--stream", "1")
        self.fails(files[0], "--first-tick", "1")
        self.fails(self.folder / "sample.run.gpu.tsv")
        self.fails(self.folder / "absent.run.early.tsv")
        write(files[0], EARLY[:-1], [])
        self.assertIn("missing column", self.fails(files[0]))


if __name__ == "__main__":
    unittest.main()
