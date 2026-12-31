# Windows build 41 · local compression probe

Run a single synthetic workload inside the sender executable. The probe does not capture the desktop, access audio, open a port, change settings or send compressed media to OBS. A separate running sender continues independently. Its load would affect a performance measurement.

## One run from PowerShell

Extract the test bundle to a local writable folder, open PowerShell there and choose one mode. The optional script starts one child, writes a numeric report in a new probe directory and waits for the result.

~~~powershell
.\Measure-Compression.ps1 -Mode generate -Color hdr -Seconds 10 -Adapter 0
~~~

The EXE also works alone. Redirect standard output, since the GUI executable has no console of its own. Use a fresh output name.

~~~powershell
$tsv = Join-Path $PWD ("probe-" + [guid]::NewGuid().ToString("N") + ".tsv")
$run = Start-Process -FilePath .\FrameRelay.exe -ArgumentList '--compression-test raw hdr 10 0' -RedirectStandardOutput $tsv -PassThru -Wait
$run.ExitCode
Get-Content -LiteralPath $tsv -TotalCount 24
~~~

Syntax is `--compression-test MODE COLOR SECONDS ADAPTER [GOODPUT_MBPS RESERVE_MBPS]`. Supply unquoted, space-separated tokens in that order. No profile or sender switches. Use hdr (PQ, BT.2020) or sdr (BT.709), 10 or 180 seconds, and a DXGI adapter index 0–31. Check the reported numeric vendor and device against the intended hardware before comparing runs. This does not select a monitor.

| Mode | Work |
| --- | --- |
| generate | GPU scene generation and fence completion only |
| raw | Existing limited-range 10-bit v210 shader, staging readback and CPU copy |
| exact | Same v210 readback, XOR against the previous frame and LZ4. Every 60th frame is independent |
| verify | Separate unpaced exact run, including an independent decoder and byte comparison of every frame |
| hevc422 | Hardware HEVC 10-bit 4:2:2 using Y210 |
| hevc420 | Explicit 4:2:0 P010 hardware candidate. This loses chroma detail relative to v210 |

Start with 10 seconds per mode. Continue to 180 only for stable candidates. Each run uses 1920×1200 and 600 or 10,800 frames. Five scenes of equal duration cover HUD text, dark gradients, scrolling motion, noise and particles, and cuts. Verify runs the same count without the 60 Hz pacing constraint. Keep its CPU time, wall time and burst measurements separate. Use exact to evaluate performance.

The optional script's -SampleGpu switch polls Windows GPU engine and memory counters for the child process about once a second. It adds work and can miss activity charged to a driver or another process. Use it in a separate diagnostic run and treat unavailable or absent counters as unknown. Record power mode, clocks, driver, temperature and competing processes separately where available. A process peak working set includes driver and runtime costs. It is distinct from the 256 MiB probe allocation budget.

## Reading the results

Require exit code 0, status ok, full_count_within_deadline 1 and every index exactly once. With missing output, a timeout, unsupported hardware or any error, keep the result as incomplete. CPU seconds cover user and kernel time of this process during the measured loop, with -1 for unavailable. The µs columns are relative to the local trial clock. Time to observed completion includes scheduling, preparation and all earlier work. The test polls encoder events between submissions and timestamps packet collection before shutdown. Their measured latency is an upper bound. Do not directly attribute the difference to encoding time.

The one- and ten-second maxima use rolling output windows. Supply both optional integer rates to model a constant-rate payload queue. Use the lowest rolling ten-second Mbps from a separate, authorized speed test and a positive allowance for PCM, headers and other costs. For example, 600 and 20 give 400 Mbps of payload budget after retaining 30% headroom. Repeat the calculation with the one-second low as a stress case. The model reports peak queue bytes, residual bytes at last output, and worst due-to-transmission time in µs. A rate over budget or more than 500 ms of modeled delay fails the estimate. There is no network test inside this command. Without rates there is no network verdict.

The Media Foundation probe requests hardware on the selected adapter, nominal 100 Mbps, low latency, a 60-frame GOP and no B frames. The driver may ignore optional settings. No automatic software, adapter, chroma or SDR fallback. A missing encoder, unsupported GPU view or rejected profile can prevent a run even if the GPU supports another encoding API. Output header checks cover HEVC frame size, profile, depth, chroma and color information, with complete HDR color signaling required in the bitstream. Packet byte counts exclude out-of-band setup and transport metadata. No video file is saved.

**A successful run measures local feasibility only.** It does not prove that a game will maintain its frame rate or that HEVC is visually lossless. Real hardware, game workload, blind comparisons against v210, network and OBS A/V tests remain separate. Never count an unsupported or partial trial as a pass.

## Source

The exact codec uses the upstream [LZ4 v1.10.0 library](https://github.com/lz4/lz4/tree/ebb370ca83af193212df4dcbadcc5d87bc0de2f0/lib) compiled into the executable. See the [BSD license](../third_party/lz4/LICENSE). The executable includes the license as Windows resource 411.
