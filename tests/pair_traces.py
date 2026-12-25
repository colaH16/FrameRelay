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

    # AC-055. Mixed video formats and audio. First-call data is never substituted
    # for missing longest-call data. A real zero must survive serialization.
    cols = ("body_cpu_ns body_detail body_max_cpu_ns body_max_unread_before_bytes "
            "body_max_unread_after_bytes body_end_ns obs_start_ns body_calls body_ns")
    def with_video(rows):
        result = rows[:1]
        for row, kind, seq in zip(rows[1:], (1, 4, 2, 1, 1, 1), (1, 4, 2, 5, 6, 7)):
            bits = row.split("\t")
            bits[3:5] = [str(kind), str(seq)]
            result.append("\t".join(bits))
        return result

    w20 = with_video(sender[0:1] + sender[3:-1]) + [sender[-1]]
    m20 = with_video(extended)
    assert run(folder, w20, m20 + [receiver[-1]])["receiver"]["video_sampling"]["inline"]["unknown"]["complete_samples"] is None
    m20[0] += "\t" + cols.replace(" ", "\t")
    for i, probes in enumerate(("0 1 0 0 0", "20 0 - - 0", "- - - - -",
                               "200 1 100 - 0", "300 1 200 3 4", "- 0 - - -"), 1):
        row = m20[i].split("\t")
        row[m20[0].split("\t").index("body_recv_ns")] = "16666667" if i < 5 else "16666666"
        m20[i] = "\t".join(row + ["" if v == "-" else v for v in probes.split()] +
                           ["1000", "3000", "3", "17000000"])
    m20.append(receiver[-1])
    result = run(folder, w20, m20)
    assert result["pairing"]["matched"] == 6 and not result["warnings"]
    groups = result["receiver"]["video_sampling"]
    sel = groups["inline"]["sampled"]
    assert sel["complete_samples"] == sel["slow_complete_samples"] == 1
    assert sel["skipped_to_next_video"] == 2 and sel["body_max_cpu_ms"]["max"] == 0
    assert groups["inline"]["unsampled"]["body_max_unread_after_bytes"]["max"] == 0
    sel = groups["split"]["sampled"]
    assert sel["packets"] == 2 and sel["complete_samples"] == 1 and sel["slow_complete_samples"] == 0
    assert sel["body_to_obs_ms"]["max"] == 0.002 and sel["body_calls"]["p50"] == 3
    assert groups["split"]["unsampled"]["body_cpu_ms"]["known"] == 0
    assert groups["split"]["unsampled"]["skipped_to_next_video"] is None
    assert result["slow_packets"][0]["body_max_unread_before_bytes"] is None
    assert result["slow_packets"][0]["body_max_cpu_ms"] == 0.0001
    broken = m20[:]
    broken[1] = broken[1].replace("\t0\t1\t0\t0\t0\t1000", "\t0\t2\t0\t0\t0\t1000")
    assert run(folder, w20, broken)["pairing"]["matched"] == 5

    # AC-067. Keep counts for failed requests outside the raised arm.
    m23 = [m20[0]+"\tqos_requested\tqos_state"]
    for i, line in enumerate(m20[1:-1]):
        split = line.split("\t")[m20[0].split("\t").index("split")] == "1"
        m23.append(line + ("\t1\t1" if split else "\t0\t0"))
    m23.append(m20[-1])
    mixed = run(folder, w20, m23)
    assert mixed["receiver"]["by_mode"] is None and mixed["warnings"]
    assert mixed["receiver"]["by_qos"]["raised"]["packets"] == 4
    i = next(i for i, line in enumerate(m23) if line.endswith("\t1\t1"))
    m23[i] = m23[i][:-1] + "4"
    arms = run(folder, w20, m23)["receiver"]["by_qos"]
    assert arms["raised"]["packets"] == 3 and arms["unconfirmed"]["packets"] == 1

    # #24. Buffer settings per run. "-" is a blank field.
    def add(rows, names, values):
        out = [rows[0] + "\t" + names.replace(" ", "\t")]
        for row, extra in zip(rows[1:-1], values):
            out.append("\t".join([row] + ["" if v == "-" else v for v in extra.split()]))
        return out + [rows[-1]]

    def check(sent, received, warning=None):
        result = run(folder, sent, received)
        assert result["pairing"]["matched"] == 6
        assert (result["receiver"]["by_mode"] is None) == bool(warning)
        assert (result["receiver"]["video_sampling"] is None) == bool(warning)
        assert any(warning in w for w in result["warnings"]) if warning else not result["warnings"]
        return result["pairing"]["runs"][0]["observed"]

    legacy = check(w20, m20)
    assert legacy["windows"]["arms"] == legacy["mac"]["arms"] == ["legacy"]
    assert legacy["windows"]["video_repeat"] == {"fresh": 0, "repeated": 0, "unknown": 5}
    assert legacy["windows"]["peak_inflight_proxy_bytes"] is None

    mib = 1 << 20
    sndbuf = "sndbuf_requested_bytes sndbuf_effective_bytes sndbuf_state"
    applied = f"{32*mib} {32*mib} 1"
    sent = add(w20, sndbuf + " video_repeat inflight_before inflight_after",
               [f"{applied} {tail}" for tail in ("0 5 9", "1 70 8", "- 0 0", "0 - -", "1 1 1", "0 2 3")])
    seen = check(sent, m20)["windows"]
    assert seen["arms"] == ["applied"] and seen["sndbuf_effective_bytes"] == [32*mib]
    assert seen["video_repeat"] == {"fresh": 3, "repeated": 2, "unknown": 0}
    assert seen["peak_inflight_proxy_bytes"] == 70
    assert check(add(w20, sndbuf, ["0 - 0"]*6), m20)["windows"]["arms"] == ["automatic"]
    for odd in (f"{128*mib} {128*mib} 1", f"{32*mib} {64*mib} 1"):
        check(add(w20, sndbuf, [applied]*5 + [odd]), m20, "mixed sndbuf")
    check(add(w20, sndbuf, [f"{32*mib} - 2"]*6), m20, "fallback sndbuf_state")
    for odd in (f"{32*mib} {16*mib} 1", f"{32*mib} - 3", f"{32*mib} - -"):
        check(add(w20, sndbuf, [odd]*6), m20, "unconfirmed sndbuf_state")

    split_at = m20[0].split("\t").index("split")
    split = [m20[0]]
    for row in m20[1:-1]:
        bits = row.split("\t")
        bits[split_at] = "1"
        split.append("\t".join(bits))
    split.append(m20[-1])
    names = "large_buffers rcvbuf_bytes unread_bytes high_video high_audio_frames high_bytes"
    def large(size, last="1"):
        return [f"1 {size} 40 1 0 8"] + ["1 - - 3 480 24"]*4 + [f"{last} {size} 12 4 480 32"]

    seen = check(w20, add(split, names, large(8*mib)))["mac"]
    assert seen["arms"] == ["large"] and seen["unread_bytes"] == {"samples": 2, "max": 40}
    assert seen["rcvbuf_bytes"] == {"samples": 2, "min": 8*mib, "max": 8*mib}
    assert seen["split_high_water"] == {"high_video": 4, "high_audio_frames": 480, "high_bytes": 32}
    check(w20, add(split, names, large(4*mib)), "clamped large_buffers")
    check(w20, add(split, names, large("-")), "unconfirmed large_buffers")
    check(w20, add(split, names, large(8*mib, "0")), "mixed large_buffers")
    check(w20, add(m20, names, large(8*mib)), "unconfirmed large_buffers")  # Inline rows
    assert check(w20, add(m20, names, ["0 131072 0 - - -"]*6))["mac"]["arms"] == ["normal"]
