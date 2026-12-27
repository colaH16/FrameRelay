# WGC callback and poll timing (Windows build 29)

Use two separate live runs to check whether recording callback times changes
sender behavior. Keep the game replay, warm-up, video rate, receiver and all
other settings fixed. Run A first and B second.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --gpu-trace baseline --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --wgc-trace --gpu-trace baseline --frame-trace
```

Only B records the existing WGC callback and drain boundaries. The option is
off by default, applies to one process and requires the exact final sequence
shown above. Probes and GPU fences are incompatible. Desktop duplication has
no WGC observations. Exit the sender normally after the receiver finishes
saving. Keep the files in `%LOCALAPPDATA%\FrameRelay\Diagnostics` private.

## Read a run

From the repository root, use Python 3.8+ with the standard library.
Substitute the actual trace paths. B needs the matching `.frames.tsv` beside
its `.wgc.tsv`. Both filenames must keep the same stem.

```powershell
python windows/analyze_wgc.py A.frames.tsv
python windows/analyze_wgc.py B.wgc.tsv
python windows/analyze_wgc.py B.wgc.tsv --stream 1 --first-tick 600 --last-tick 11399 --details
```

The last example selects 10,800 scheduled slots at 60 fps. Use the actual
stream and inclusive tick bounds for the measured segment. The script reads
the entire files to validate them and keep context outside the selection.
JSON output goes to standard output. Without bounds it covers all WGC ticks.

* `frames` and `wgc` describe the whole files. Check `complete`, byte counts,
  row counts, footer status and losses first. A missing footer gives null
  status and loss. Callback publication order can differ from entry order,
  so a loss in either file makes callback timing unknown throughout the run.
  Incomplete frame data also disables transition comparisons. Individual
  recorded frame outcomes remain visible.
* `counts` separates fresh and repeated local video writes, other outcomes,
  skipped scheduling slots and submission coverage. `repeat_state` uses the
  **repeat tick**. With zero older jobs and retry result 1 it reports
  `no_prior`. With older work and result 2 it reports `retry_busy`. Other
  combinations are unknown. These observations cannot establish GPU completion
  time or delivery to the receiver.
* `transitions` compares the **previous tick's** submission with the selected
  tick's outcome. Compare `no_submit_to_repeat` with `submit_to_fresh` and
  the other two combinations. A tick without a submission can still have
  older pending jobs. `empty_to_repeat` and `empty_to_fresh` count the subset
  with no submission, no work pending at the end, no regular dequeue and no
  chosen frame. Both ticks must have completed local writes in the same stream
  and generation without a skipped slot. Unpaired results count as unknown.
* `polls` covers selected regular drains. `preceding_polls` uses the previous
  drains for each transition group. For each interval, `observed`, `none`
  and `unknown` count intervals. `callbacks` counts entries in known intervals.
  `first_gap_ns` gives the minimum, lower median and maximum time to the first
  callback after a regular drain. `next_early` counts the next early drain
  results. `next_early_after_callback` restricts this to intervals with a
  callback. The callback may itself have arrived after that early drain.
* `--details` adds per-tick observations, consecutive ticks without submission,
  selected identifiers and retry results. Each row's transition ends at that
  tick. Its timing fields describe its own poll. Use the original frame trace
  for all candidate replacements, discarded jobs and partial stages.

## Interpret the clock

Use Windows QPC nanoseconds throughout. For a regular drain on tick T,
`during` is strictly between its begin and end. `after` starts strictly
after its end and stops strictly before the next regular drain begins.
That same interval is `before` for the next drain. Never add both counts.
The first gap is measured from the end on T. Null means no measured gap.
Check `after` to distinguish a known zero callbacks from an unknown interval.

The analyzer groups callbacks by stream and generation and sorts their QPC
times. Ties within an interval or on its boundaries, absent registration,
failed or invalid polls and interrupted spans give unknown observations.
There is no preceding interval at startup or following interval at shutdown.
`wgc.unplaced_callbacks` counts recorded entries outside known intervals
across the whole run. A callback marks entry to the handler. It cannot
identify an individual image or tell when that image became available.

## Numeric field reference

A blank field is inapplicable or unfinished. A measured zero is written as 0.
The separate `.wgc.tsv` file has a 64 MiB limit.

| Column | Meaning |
| --- | --- |
| `row`, `lost_before` | Sequence starting at 1 and omitted records preceding this row. |
| `kind` | 1 callback, 2 sender tick. |
| `stream`, `generation` | Local stream and capture generation. Callback rows keep the generation at registration. |
| `tick` | Executed sender slot on a tick row. A callback has no tick assignment. |
| `callback_qpc_ns` | Callback entry time. |
| `wait_generation` | Generation before the wait. It can differ from the regular drain generation. |
| `watch` | 1 if the first wait included the notification handle, 0 otherwise. |
| `wait_result` | 0 no wait, 1 timer, 2 event, 3 failure. Records the returned result even when signals race. |
| `early_reason` | 1 no prior window, 2 deadline reached, 3 outside the inclusive 0.5–20 ms range, 4 no notification handle, 5 timer returned, 6 insufficient slack after event, 7 preparation attempted, 8 wait failure. |
| `early_begin_qpc_ns`, `early_end_qpc_ns` | Existing early pool drain boundaries. |
| `regular_begin_qpc_ns`, `regular_end_qpc_ns` | Existing regular pool drain boundaries. |

The footer is `#end`, status (0 normal, 1 size limit, 2 write failure),
rows written and rows lost. A missing footer or partial row means incomplete data.

Join `.frames.tsv` by run, stream and tick. Check `early_generation` against
`wait_generation` and `tick_generation` against `generation`. In each drain,
state 1 means completed and 2 failed. Check `dequeued`, `held_before`,
`replaced` and `choice_id` with the corresponding prefix. A zero dequeue
can still leave a held choice. For a submitted candidate match `submitted_id`
to the **submit** row's `candidate_id` in `.gpu.tsv` within the same stream,
generation and `submit_tick`. Follow its `job` through later events. A reused
staging slot cannot identify a job. See the [frame and GPU trace reference](../README.md#trace-every-video-tick-experimental-windows-build-26).

## Check measurement impact

For a paired trial, use the same build for four 180-second segments in
A, B, B, A order. Check the actual applied options, packet order and receiver
coverage separately. Compare repeats by type, scheduling, audio, game FPS,
display latency, CPU use, file sizes and log loss. Inspect new gaps, losses
or changed conditions immediately after the first pair. Hold further testing
if coverage is inadequate or both pairs show more repeats in B. A rise in
one pair is inconclusive. Direction alone cannot establish a cause.
