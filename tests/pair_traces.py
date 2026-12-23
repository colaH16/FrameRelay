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
