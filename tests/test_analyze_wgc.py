"""AC-091, AC-092. Exercise the offline command with synthetic numeric rows."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CLI = Path(__file__).resolve().parents[1] / "windows" / "analyze_wgc.py"
FRAME = """row lost_before stream generation tick mode outcome skipped submitted_id pending_end
tick_generation tick_state tick_notifications tick_dequeued tick_choice_id early_generation
early_state early_dequeued collected_id sent_id pending_before retry_result""".split()
WGC = """row lost_before kind stream generation tick callback_qpc_ns wait_generation watch
wait_result early_reason early_begin_qpc_ns early_end_qpc_ns regular_begin_qpc_ns regular_end_qpc_ns""".split()


def write(path, columns, rows, footer=True, lost=0):
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, columns, delimiter="\t")
        writer.writeheader()
        for i, row in enumerate(rows, 1):
            writer.writerow(dict({"row": i, "lost_before": 0}, **row))
        if footer:
            file.write(f"#end\t0\t{len(rows)}\t{lost}\n")


class TestAnalysis(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.frames = Path(folder.name) / "sample.run.frames.tsv"
        self.wgc = Path(folder.name) / "sample.run.wgc.tsv"
        self.rows, self.events = [], []
        for t in range(4):
            self.rows.append(dict(stream=1, generation=1, tick=t, mode=2, outcome=1, skipped=0,
                                  tick_generation=1, tick_state=1, tick_notifications=0,
                                  tick_dequeued=1, tick_choice_id=t+2, submitted_id=t+2,
                                  pending_before=1, pending_end=1, collected_id=t+1, sent_id=t+1))
            self.events.append(dict(kind=2, stream=1, generation=1, tick=t, wait_generation=1,
                                    watch=1, wait_result=1, early_reason=5,
                                    regular_begin_qpc_ns=t*100+10, regular_end_qpc_ns=t*100+20))
        self.rows[1].update(submitted_id=0, pending_end=0, tick_dequeued=0, tick_choice_id=0)
        self.rows[2].update(outcome=2, collected_id=0, sent_id=2, retry_result=1, pending_before=0,
                            early_generation=1, early_state=1, early_dequeued=0)
        self.events[2].update(wait_result=2, early_reason=7, early_begin_qpc_ns=190, early_end_qpc_ns=200)

    def analyze(self, *args, baseline=False, **options):
        write(self.frames, FRAME, self.rows)
        write(self.wgc, WGC, self.events, **options)
        path = self.frames if baseline else self.wgc
        return json.loads(subprocess.check_output([sys.executable, str(CLI), str(path), "--details", *args]))

    def callbacks(self, *times, stream=1, generation=1):
        self.events.extend(dict(kind=1, stream=stream, generation=generation, callback_qpc_ns=t)
                           for t in times)

    def test_controls_and_window(self):
        self.callbacks(160, 115, 126, 80)  # Callback publication order can differ.
        self.callbacks(121, stream=2)
        self.callbacks(122, generation=2)
        result = self.analyze()
        first, empty, repeat, last = result["ticks"]
        self.assertEqual(result["counts"]["fresh"], 3)
        self.assertEqual(result["wgc"]["unplaced_callbacks"], 2)
        self.assertEqual(result["counts"]["empty_to_repeat"], 1)
        self.assertEqual(result["transitions"]["submit_to_fresh"], 2)
        self.assertEqual(result["repeat_state"]["no_prior"], 1)
        self.assertIsNone(first["before"])
        self.assertIsNone(last["after"])
        self.assertEqual([empty[k] for k in ("before", "during", "after", "first_gap_ns")], [1, 1, 2, 6])
        self.assertEqual(empty["next_early"], "empty")
        self.assertEqual([repeat[k] for k in ("watch", "wait_result", "early_reason")], [1, 2, 7])
        result = self.analyze("--stream", "1", "--first-tick", "2", "--last-tick", "2")
        self.assertEqual(result["ticks"], [repeat])
        group = result["preceding_polls"]["no_submit_to_repeat"]
        self.assertEqual(group["first_gap_ns"]["min"], 6)
        self.assertEqual(group["next_early_after_callback"], {"empty": 1})

    def test_busy_and_late_collection(self):
        self.rows[1].update(pending_end=1)
        self.rows[2].update(pending_before=1, retry_result=2, submitted_id=0)
        result = self.analyze(baseline=True)
        self.assertEqual(result["counts"]["empty_to_repeat"], 0)
        self.assertEqual(result["repeat_state"]["retry_busy"], 1)
        self.assertEqual(result["ticks"][2]["no_submit_streak"], 2)
        self.assertEqual(result["transitions"]["no_submit_to_fresh"], 1)
        self.assertNotIn("polls", result)

    def test_unknown(self):
        self.callbacks(20, 150, 150, 310)
        result = self.analyze()
        self.assertEqual(result["polls"]["after"]["unknown"], 4)
        self.assertEqual(result["polls"]["during"]["unknown"], 2)
        self.events[2].update(generation=2)
        self.rows[2].update(generation=2, tick_generation=2)
        self.rows[0].update(tick_notifications=-1)
        result = self.analyze()
        self.assertEqual(result["transitions"]["unknown"], 3)
        self.assertIsNone(result["ticks"][0]["during"])
        self.assertEqual(result["ticks"][1]["next_early"], "unknown")

    def test_skips_duplicate_and_missing_tick(self):
        self.rows[3].update(tick=4, skipped=1)
        self.events[3].update(tick=4)
        self.events.append(self.events[0].copy())
        del self.events[1]
        result = self.analyze()
        self.assertEqual(result["polls"]["during"]["unknown"], 2)
        self.assertEqual(result["polls"]["after"]["unknown"], 4)
        self.assertEqual(result["counts"]["skipped"], 1)
        self.assertEqual(result["ticks"][3]["transition"], "unknown")

    def test_frame_loss_and_unknown_retry(self):
        self.rows[1].update(lost_before=1, row=3)
        self.rows[2].update(retry_result=3)
        result = self.analyze()
        self.assertFalse(result["frames"]["complete"])
        self.assertEqual(result["polls"]["after"]["unknown"], 4)
        self.assertEqual(result["transitions"], {"unknown": 4})
        self.assertEqual(result["repeat_state"]["unknown"], 1)

    def test_incomplete(self):
        for options in (dict(footer=False), dict(lost=1), {}):
            if not options:
                self.events[2].update(row=4, lost_before=1)
            result = self.analyze(**options)
            self.assertFalse(result["wgc"]["complete"])
            self.assertEqual(result["polls"]["after"]["unknown"], 4)
            self.assertEqual(result["counts"]["repeat"], 1)


if __name__ == "__main__":
    unittest.main()
