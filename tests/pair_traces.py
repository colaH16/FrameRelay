"""Exercise the CLI without any recorded user traffic."""
import json
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

cli = Path(__file__).resolve().parents[1] / "mac" / "pair_traces.py"
base = "stream ordinal media_end kind sequence timestamp body_bytes lost_before"
win = "header_ns body_ns rwin_ms"
mac = ("read_gap_ns obs_ns lock_wait_ns lock_hold_ns grow_ns convert_ns "
       "post_obs_ns header_recv_ns body_recv_ns")
mac19 = ("split queue_wait_ns queue_depth backpressure_ns delivered body_max_ns body_max_call "
         "body_max_offset_bytes body_max_request_bytes body_max_return_bytes body_sample_call "
         "body_sample_recv_ns body_sample_cpu_ns body_sample_unread_before_bytes body_sample_unread_after_bytes")


def trace(extra, stamps, stream, skip=0, loss=None):
    yield (base + " " + extra).replace(" ", "\t")
    for i, stamp in enumerate(stamps, start=1):
        ordinal = i + skip
        fields = [stream, ordinal, ordinal*56, 2, stamp, 2**60+stamp, 8, int(i == loss)]
        fields += [18_000_000 if stamp == 5 else 1, 7, ""] if extra == win else [300, 200, 0, 0, 0, 0, 0, 1, 2]
        yield "\t".join(map(str, fields))
    yield "#end\t0"


def run(folder, sender, receiver):
    a, b = Path(folder)/"w.tsv", Path(folder)/"m.tsv"
    a.write_text("\n".join(sender)+"\n")
    b.write_text("\n".join(receiver)+"\n")
    return json.loads(subprocess.check_output([sys.executable, str(cli), str(a), str(b)]))


with TemporaryDirectory() as folder:
    sender = list(trace(win, range(8), 1, 7))
    receiver = list(trace(mac, range(2, 8), 3))
    result = run(folder, sender, receiver)
    assert result["pairing"]["matched"] == 6
    assert result["pairing"]["runs"][0]["media_end_offset"] == -9*56
    assert result["slow_packets"][0]["rwin_ms"] is None
    assert len(result["slow_packets"][0]["previous"]) == 3
    assert result["slow_packets"][0]["key"][2] == 2**60+5
    # AC-050. Rows from #18 retain an unknown mode and delivery status.
    assert result["receiver"]["by_mode"]["unknown"]["packets"] == 6
    assert result["receiver"]["all_matched"]["delivery"]["unknown"] == 6
    assert result["receiver"]["all_matched"]["queue_wait_ms"]["known"] == 0
    assert result["receiver"]["recv_samples"] == []

    extended = [receiver[0] + "\t" + mac19.replace(" ", "\t")]
    for i, row in enumerate(receiver[1:-1]):
        bits = row.split("\t")
        if i < 2:
            added = [0, "", "", "", 1, 250, 1, 0, 8, 8, "", "", "", "", ""]
        elif i == 3:
            bits[base.split().index("lost_before") + 1 + mac.split().index("post_obs_ns")] = ""
            added = [1, 200_000, 3, 400_000, 1, 60_000, 2, 1, 7, 7, 1, 25_000, 500, 1, 0]
        else:
            added = [1, "", "", 130_000, 0, 100, 2, 1, 7, -1, "", "", "", "", ""]
        extended.append("\t".join(bits + list(map(str, added))))
    result = run(folder, sender, [*extended, receiver[-1]])
    assert result["pairing"]["matched"] == 6
    modes = result["receiver"]["by_mode"]
    assert modes["inline"]["packets"] == 2 and modes["inline"]["queue_wait_ms"]["known"] == 0
    assert modes["split"]["packets"] == 4 and modes["split"]["queue_wait_ms"]["max"] == 0.2
    assert modes["split"]["delivery"] == {"cancelled": 3, "delivered": 1, "unknown": 0}
    slow = result["slow_packets"][0]
    assert slow["post_obs_ms"] is None and modes["split"]["post_obs_ms"]["unknown"] == 1
    assert slow["body_max_call"] == 2 and slow["body_sample_call"] == 1
    assert slow["body_max_request_bytes"] == 7 and slow["body_sample_unread_after_bytes"] == 0
    assert result["receiver"]["recv_samples"][0]["body_sample_cpu_ms"] == 0.0005
    partial = run(folder, sender, list(trace(mac, range(2, 8), 3, loss=4))[:-1])
    assert partial["warnings"] and partial["pairing"]["matched"] == 5
    assert not partial["slow_packets"]
    dup = run(folder, sender, trace(mac, [2, 3, 4, 4, 5], 1))
    assert dup["pairing"]["matched"] == 2 and dup["mac"]["duplicate_key_rows"] == 2
    reset = receiver[:4] + list(trace(mac, range(5, 8), 4))[1:]
    result = run(folder, sender, reset)
    assert result["pairing"]["matched"] == 6 and not result["slow_packets"][0]["previous"]
    ambiguous = run(folder, sender, trace(mac, [2, 3, 99, 4, 5], 1))
    assert not ambiguous["pairing"]["matched"]
    receiver_path = Path(folder)/"m.tsv"
    invalid = subprocess.run([sys.executable, str(cli), str(receiver_path), str(receiver_path)],
                             capture_output=True, text=True)
    assert invalid.returncode and "rwin_ms" in invalid.stderr
