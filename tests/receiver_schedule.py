"""AC-062. Synthetic thread states, frame gaps and media ordering."""
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "mac"))
import receiver_schedule as rs

KEY = (42, 10, 20, 1)
ROW = dict(zip(rs.IDENTITY, KEY), body_start_ns=100, body_end_ns=200, body_ns=100,
           body_max_start_ns=120, body_max_end_ns=190, body_max_ns=70, body_max_call=1)


def timeline(*events):
    with TemporaryDirectory() as d:
        p = Path(d) / "states.tsv"
        with p.open("w") as f:
            print(*rs.COLUMNS, sep="\t", file=f)
            for event in events:
                print(*KEY, *event, sep="\t", file=f)
        return rs.Timeline(p)


class ScheduleTest(unittest.TestCase):
    def test_clipped_intervals(self):
        t = timeline((80, 130, 1, 0, 0), (130, 155, 2, 1_000_000, 0), (155, 210, 3, 0, 0))
        body, call = rs.intervals(ROW, t)
        self.assertEqual(body, (dict(running=30, runnable=25, blocked=45), None))
        self.assertEqual(call, (dict(running=10, runnable=25, blocked=35), None))
        self.assertIsNone(rs.intervals(dict(ROW, body_max_ns=69), t)[1][0])
        self.assertIsNone(rs.intervals(dict(ROW, body_max_start_ns=90), t)[1][0])
        self.assertEqual(rs.intervals(ROW, rs.Timeline())[0][1], "no_system_trace")
        for key in rs.IDENTITY:
            self.assertEqual(rs.intervals(dict(ROW, **{key: 99}), t)[0][1], "unmatched_identity")

    def test_unknown(self):
        for event, reason in [((100, 200, 1, 1_000_001, 0), "clock_uncertainty"),
                              ((100, 200, 0, 0, 0), "lost_or_unknown_state"),
                              ((100, 200, 3, 0, 1), "lost_or_unknown_state"),
                              ((101, 200, 2, 0, 0), "incomplete_coverage")]:
            self.assertEqual(rs.intervals(ROW, timeline(event))[0], (None, reason))
        t = timeline((0, 150, 2, 0, 0), (151, 200, 2, 0, 0))
        self.assertIsNone(rs.intervals(ROW, t)[0][0])
        with self.assertRaises(ValueError):
            timeline((0, 150, 1, 0, 0), (149, 200, 2, 0, 0))

    def test_old_log(self):
        with TemporaryDirectory() as d:
            paths = [Path(d) / name for name in ("win", "mac")]
            for path, fields in zip(paths, (rs.packets.WIN, rs.packets.MAC)):
                with path.open("w") as f:
                    print(*rs.packets.IDENT, "lost_before", *fields, sep="\t", file=f)
                    for i, seq in enumerate((1, 3, 4), 1):
                        print(1, i, 56*i, 1, seq, 10 + seq*rs.NS//60, 8, 0,
                              *([1]*len(fields)), sep="\t", file=f)
                    print("#end\t0", file=f)
            report, = rs.analyze(*paths, 60)["comparisons"]
            self.assertEqual(report["missing_write_timings"], 3)
            self.assertIsNone(report["ticks_not_confirmed_in_writes"])
            self.assertEqual(report["skipped_ticks"], 1)
            self.assertEqual(report["before_gap"]["body"]["unknown"], 1)

    def test_sender_order(self):
        # An audio write spans skipped tick 3 before video 2 is written.
        pairs = []
        for i, (kind, seq) in enumerate([(1, 1), (2, 1), (1, 2), (1, 4), (1, 6)], 1):
            w = dict(kind=kind, sequence=seq, timestamp=10 + seq * rs.NS // 60,
                     ordinal=i, stream=1, body_bytes=8, header_ns=1, body_ns=1,
                     start_ns=10 + seq * rs.NS // 60)
            m = dict(ROW, ordinal=i, split=1)
            for field in ("body_start_ns", "body_end_ns", "body_max_start_ns", "body_max_end_ns"):
                m[field] += i * 100
            pairs.append((w, m))
        pairs[1][0].update(start_ns=50_000_010, body_ns=16_666_666)
        pairs[2][0].update(start_ns=66_666_678)
        pairs[3][0].update(start_ns=80_000_010)
        t = timeline((100, 700, 2, 0, 0))
        result = rs.compare(pairs, t, 60)
        # AC-067. Legacy rows stay unknown. Never pool different QoS outcomes.
        self.assertIsNone(result["qos_state"])
        raised = [(w, dict(m, qos_requested=1, qos_state=1)) for w, m in pairs]
        self.assertEqual(rs.compare(raised, t, 60)["qos_state"], 1)
        raised[-1][1]["qos_state"] = 4
        self.assertEqual(rs.compare(raised, t, 60)["excluded"], "mixed_receiver_qos")
        for _, row in raised:
            row["qos_state"] = 4
        self.assertEqual(rs.compare(raised, t, 60)["excluded"], "receiver_qos_not_confirmed")
        self.assertEqual(result["skipped_ticks"], 2)
        self.assertEqual(result["ticks_not_confirmed_in_writes"], 1)
        self.assertEqual(result["writes_covering_ticks"][0]["win_ordinal"], 2)
        self.assertEqual(result["before_gap"]["body"]["verified"], 2)
        self.assertEqual(result["before_normal"]["videos"], 1)
        self.assertEqual(result["before_covering_write"]["videos"], 1)
        self.assertIn("excluded", rs.compare(pairs, t, 59))
        pairs[2][0]["start_ns"] -= 2
        self.assertEqual(rs.compare(pairs, t, 60)["excluded"], "overlapping_sender_writes")
        pairs[2][0]["start_ns"] += 2
        pairs[2][1]["body_start_ns"] -= 1
        self.assertEqual(rs.compare(pairs, t, 60)["excluded"], "overlapping_receiver_bodies")
        pairs[2][1]["body_start_ns"] += 1
        for field in ("start_ns", "header_ns", "body_ns"):
            missing = [(dict(w, **{field: None}) if i == 1 else w, m)
                       for i, (w, m) in enumerate(pairs)]
            report = rs.compare(missing, t, 60)
            self.assertEqual(report["missing_write_timings"], 1)
            self.assertIsNone(report["ticks_not_confirmed_in_writes"])
            self.assertEqual(report["skipped_ticks"], 2)
        pairs[1][0]["start_ns"] += 1
        pairs[2][0]["start_ns"] += 1
        self.assertEqual(rs.compare(pairs, t, 60)["writes_covering_ticks"], [])
        pairs[-1][1]["trace_session"] += 1
        self.assertIn("excluded", rs.compare(pairs, t, 60))


if __name__ == "__main__":
    unittest.main()
