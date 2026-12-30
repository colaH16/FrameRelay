# Follow-up early WGC submission (Windows build 39)

`--wgc-early-submit` allows one GPU submission in the wait before a tick. If
that image is sent at tick T and the regular poll of T finds no new frame,
tick T+1 can have nothing left to send but a repeat. `--wgc-early-followup`
allows one more early submission in the wait before T+1.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --gpu-trace fence --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --wgc-early-followup --gpu-trace fence --frame-trace
```

The first command is the comparison without the follow-up. For use without
diagnostics, run
`./FrameRelay.exe --retry-readback-pair-4ms --wgc-early-submit --wgc-early-followup`.

The option is experimental, off by default, never saved and applies to one
process. Its place is directly after `--wgc-early-submit`. It works only with
WGC app capture at 60 FPS and has no effect otherwise. The receiver, wire
format and send schedule are unchanged. These commands are refused with exit
code 87:

* the option alone, twice, or anywhere other than directly after `--wgc-early-submit`
* `--port N` between the retry option and its modifiers
* any combination with `--early-window-trace`, in any order. A second
  submission would end the observation of the first one.

## When it submits

All of these must hold at T:

* The wait before T submitted early for the first time (depth 1), and that
  image was collected and sent completely as a fresh image.
* The regular poll of T completed. It dequeued, held and chose no frame.
* T copied and submitted nothing. No copy or readback is left.
* T came directly after the previous tick.

The next wait can then submit once more (depth 2). It uses the early poll that
this wait performs anyway and needs a frame, the same capture and target, and
an empty slot. At least 12 ms must be left directly after the poll and again
directly before the copy. If only time is short, the regular poll keeps the
frame.

An unused, refused or failed opportunity is lost. Depth 2 never allows another
follow-up. A later tick can start again with a first submission. T-1, T and T+1
submit at most 0, 1 and 2 jobs, so three in total. The option adds no poll,
wait, timer, thread, queue, Map or extra Flush. The additional job does use GPU
time and can compete with the game.

The decision does not depend on any trace.

## Trace columns

With the option, four columns follow the last column of the frame trace.
Without it the format is the one of build 38. A blank does not apply.

| Column | Meaning |
| --- | --- |
| `follow_eligible` | 1 if this wait was allowed a follow-up, otherwise 0. |
| `follow_first_tick` | T, the tick of the first submission that it follows. |
| `follow_skip` | Why no follow-up was submitted, numbered as `pre_skip`. Blank after one, and if the previous tick had no early submission. 1 if nothing was sent before. |
| `pre_depth` | Depth of the job that reached the GPU queue in this wait: 0 none, 1 first, 2 follow-up. Set even if the submission failed after that. |

The `pre_*` columns describe the one attempt of the wait at either depth. If
the previous tick had an early submission but allows no follow-up, `pre_skip`
stays 3 and `follow_skip` has the reason.

## Compare runs

Use Python 3.8+ from the repository root. Exit the sender normally first.

```powershell
python windows/compare_followup.py --off A.frames.tsv --on B.frames.tsv
python windows/compare_followup.py --off A.frames.tsv 81234567890 --on B.frames.tsv 91234567890 --on C.frames.tsv 101234567890 --off D.frames.tsv 111234567890 --qpc-hz 10000000 --seconds 180
```

The number after a file is the start of its selection. With `--qpc-hz` it is in
raw QPC ticks, otherwise in QPC nanoseconds. The end is excluded. Give a start
for every run or for none. `--details` lists the cases.

A row after missed slots covers the time from its expected slot (`due_ns`) to
its executed one (`slot_ns`). If the start or end of the selection falls
between them, the command refuses it instead of reporting wrong counts. Choose
another start or length.

Runs without the option can come from build 35 or later. For a comparison use
the same build, scene, settings and warm-up on both sides. The command refuses
a run on the wrong side, a run with an `.early.tsv` file and a run in which any
selected row has early submission off or blank. Runs in different folders can
have the same file name.

Three groups are reported separately:

* `common`: opportunities that both sides can recognize. The first image was
  sent at T, the regular poll was empty and no work was left. T+1 followed in
  the same stream and capture and had a frame and 12 ms directly after its
  early poll. Refused and failed follow-ups are included.
* `first_empty`: every first submission whose regular poll was empty.
  `not_common` counts why the others are not in the first group.
* `whole`: every scheduled slot, with fresh, repeated and missed slots. Repeats
  without an older job are separate from those with an unfinished one.
  `rows_with_unknown_missed` counts rows that ended before their tick.

For the first two groups `t1` is the repeat directly at T+1. `t1_to_t4` covers
four ticks and counts a tick shared by several cases once in
`distinct_repeat_ticks`. A case cut by the end of the selection, a lost row, a
skipped slot, a new stream or capture, or a tick that sent nothing appears in
`unsettled` with its reason. It does not count as free of repeats.

`followup` tells what happened at the common opportunities with the option. It
is null without it. Those runs do not show whether a follow-up would have
passed its final check.

`p99_ns` holds the lateness of ticks, the time from the start of a GPU
submission to its observed fence, and the time between the starts of
audio writes. The last two need the `.gpu.tsv` and `.packets.tsv` files beside
the frame trace. Null means unknown. With a start, audio writes are selected by
their own start time, also before the first and after the last video packet.
Without one, only audio between the first and last video packet counts.
Intervals never cross streams.

`comparison` contains the result:

* `undecided`: `undecided_because` names what is missing, for example fewer than
  30 common opportunities on a side, an incomplete file, contradicting columns
  or no repeats without the option. `not_only_wgc` means that a selected row had
  another or an unknown capture mode (`rows_without_wgc`).
  `not_sent_after_opportunity` means that a tick from T+1 to T+4 of a common
  opportunity sent nothing. One such row or tick on either side is enough.
* `reduction_met`: the repeat rate at T+1 fell by at least half and the
  repeated ticks per case from T+1 to T+4 fell too.
* `reduction_not_met`: anything else.

`hold_because` lists costs whose p99 rose by more than 5%, whatever the result.
`unknown_costs` lists those without a usable ratio. Look at the absolute
difference of a zero baseline yourself. The limit of 30 is provisional and not
a test of significance. No result is a reason to change a default.

## Limits

* A sent image is a completed local write, not a displayed one. Match packets
  with `mac/pair_traces.py`.
* The command does not read game frame times, display latency, CPU use or
  receiver queues. Check them separately.
* A fence time is when completion was observed, an upper bound.
* Changing the cursor setting can cancel an opportunity. Such a run can be
  reported as contradicting.
