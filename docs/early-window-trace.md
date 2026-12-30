# Polls after an early WGC submission (Windows build 38)

After an early submission, the regular poll of the same tick sometimes finds
no frame. This trace records what surrounded that poll. It observes existing
polls, waits and callbacks only. It adds no pool access, wait, copy,
submission, Map, Flush, GPU query or notification registration. If the first
new frame is about to be replaced, the sender also reads its time property.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --gpu-trace fence --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --early-window-trace --gpu-trace fence --frame-trace
```

The option is off by default, never saved and applies to one process. It
requires early submission, the fence trace and the frame trace. Use the
commands above for comparisons. The parser also accepts these variations:

* `--send-buffer-mib` can be 32, 128 or 256, or left out.
* One WGC setting (`--wgc-default`, `--wgc-8ms`, `--wgc-12ms` or
  `--wgc-pool3`) can directly follow `--profile`.
* `--retry-readback-pair-4ms --wgc-early-submit` stays together. It can come
  first, or before or after the send buffer option.
* `--port N` can be added once, for example first or last. It cannot separate
  an option from its value, the retry pair or the three trace options.

`--early-window-trace --gpu-trace fence --frame-trace` stays in this order
after all other options except `--port`. Other combinations are refused with
exit code 87. So is a saved Target FPS other than 60 or app capture turned
off. Desktop capture produces no rows. Build 39 also refuses this trace
together with [`--wgc-early-followup`](early-followup.md), in any order.

Exit the sender normally. The extra `.early.tsv` file is written to
`%LOCALAPPDATA%\FrameRelay\Diagnostics` and holds numbers only. Keep it
private. It stops at 256 windows or 1 MiB. Streaming continues at the limit
or after a write error.

## Read a run

Use Python 3.8+ from the repository root. Keep `.frames.tsv` and `.gpu.tsv`
beside `.early.tsv` with the same stem. Give the frame trace itself for a run
without the option. Several runs add a total.

```powershell
python windows/analyze_early.py A.early.tsv
python windows/analyze_early.py A.frames.tsv B.early.tsv C.early.tsv D.frames.tsv
python windows/analyze_early.py A.early.tsv --stream 1 --first-tick 600 --last-tick 11399 --details
python windows/analyze_early.py A.early.tsv --presentmon A.csv --qpc-hz 10000000
```

T is the tick whose wait submitted early.

* `polls` groups the early submissions by the regular poll of T. The classes
  are `empty`, `regular_submit` (the control group), `copied_not_submitted`,
  `chosen_not_copied`, `poll_skipped`, `poll_failed` and `unknown`. `flags`
  counts held and replaced frames, the dequeue limit and pending readbacks.
* `outcomes` lists the local writes from T-1 to T+3. A tick is unknown after a
  skipped slot, a lost row or a change of stream or generation.
* `early_image` tells where the early image was sent, or that it was superseded.
  It needs the same generation, and a sent image must be marked `sent_pre`.
* `observation` tells whether the new file covers the submission. Only
  `observed` windows supply times. They need T and T+1 as consecutive executed
  ticks of one stream and generation, polls that agree in both files and valid
  times. `tick_skipped` and `next_unlinked` mean that such a tick is missing.
  `ended_early` keeps its cause in `end_reason` with `--details`.
* `callbacks` counts entries between the submission and T's poll (`before_t`),
  during that poll and from its end to the end of the window (`after_t`). The
  other spans divide `after_t` and must not be added to it. `to_next` starts
  at the previous poll, which is T's if there was no early poll.
* `first_source` is the poll that dequeued the first new frame. The frame
  became ours between that poll's two times. `first_source_time_against_t`
  compares the frame's own time with T's poll.
* `fence_against_t` uses the time the fence was observed, an upper bound.
* `known_callback_empty` counts the empty polls in `observed_empty` whose
  callbacks before, during and after T's poll are all known, including a
  measured zero. Unfinished or omitted callbacks and boundary ties do not
  count. `judgement` is `hold` below 5 of them. Five is an exploratory minimum
  and says nothing about statistical significance.

PresentMon needs raw QPC ticks. The recognized columns are `QPCTime` or
`TimeInQPC` with `msUntilDisplayed`, and `CPUStartQPC` with `CPUBusy` and
`DisplayLatency`. Check their meaning in your version or name the columns with
`--pm-columns`. Take `--qpc-hz` from `QueryPerformanceFrequency` on the same
PC, for example `[Diagnostics.Stopwatch]::Frequency`. Select one source with
`--pm-process` and `--pm-swapchain`. `presents` and `estimated_displays` stay
separate. A file that does not cover the window gives unknown, and so does a
missing display time near it.

Some files name 26 columns in the header while the rows end at the 20th,
which can be `QPCTime`. Such rows are usable. Values past the end of a row are
unknown. Check that `QPCTime` holds raw ticks.

The CSV does not show lost ETW events. Check the PresentMon console output for
losses. Until then a zero is reported as unknown and other counts can be too
low. Add `--pm-loss-checked` only if the console was kept and shows no loss.

## Limits

* A callback does not identify a frame. Never pair callbacks, presents and
  frames one to one.
* Equal or boundary times, blanks, invalid times, losses, omissions and
  incomplete files give unknown for the affected result. Unknown is not zero.
* Notifications before the window opened are unknown.
* A frame time before an empty poll does not show that the frame was available
  to that poll. These records cannot establish a driver cause or whether
  waiting longer would have helped.
* Without the new file, the time of a replaced first frame is unknown.

## Columns

A blank does not apply, `-1` is unavailable and `0` is a measured zero. Times
are QPC nanoseconds. The footer is `#end`, status (0 normal, 1 limit, 2 write
failure), rows written and windows lost. A missing footer means incomplete data.

| Column | Meaning |
| --- | --- |
| `row`, `lost_before` | Sequence starting at 1 and rows lost before this one. |
| `stream`, `generation`, `submit_tick` | Join `stream`, `pre_generation` and `expected_tick` in `.frames.tsv`. |
| `end_reason` | 1 completed, 2 submission failed, 3 poll failed, 4 capture ended, 5 stream ended or a newer window. |
| `begin_qpc_ns`, `submit_end_qpc_ns`, `close_qpc_ns` | Submission decided, submission returned, observation closed. |
| `source_id`, `source_stamp_ns` | Frame submitted early and its own time. |
| `t_*` | Regular poll of T. |
| `next_early_*`, `next_*` | Existing early and regular polls of T+1. |
| `*_state` | 1 completed, 2 failed, blank if the poll did not run. |
| `*_first_id`, `*_last_id`, `*_dequeued`, `*_limit`, `*_choice_id` | As in the frame trace. |
| `next_wait_result`, `next_early_reason` | `wait_result` and `early_reason` of the [WGC trace](wgc-trace.md), for T+1. |
| `first_id`, `first_poll` | First new frame and its poll: 1 T, 2 early T+1, 3 regular T+1. |
| `first_stamp_ns`, `first_stamp_from` | Its time, from 1 the existing measurement or 2 the additional property read. |
| `t_selected_*`, `next_selected_*` | Frame chosen by T and T+1 and its time. An ID of 0 means none. |
| `callbacks`, `callbacks_missing`, `callbacks_omitted` | Entered, unfinished at the close, beyond the eight stored times. |
| `callback1_qpc_ns` to `callback8_qpc_ns` | Entry times. Not necessarily in order. |

## Check the measurement itself

Keep early submission on and compare the option off, on, on, off for 180
seconds each with the same build, replay and warm-up. Compare repeats, missed
slots, audio, game FPS and lows, display latency, CPU use, file sizes and
losses. Inspect new gaps, losses or errors after the first pair. Hold further
testing if both pairs repeat more with the option on. One pair is inconclusive.
