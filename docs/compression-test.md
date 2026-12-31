# Windows build 43 · local compression probe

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

Syntax is `--compression-test MODE COLOR SECONDS ADAPTER [--mft INDEX [--pixels]] [GOODPUT_MBPS RESERVE_MBPS]`. Supply unquoted, space-separated tokens in that order. No profile or sender switches. Use hdr (PQ, BT.2020) or sdr (BT.709), 10 or 180 seconds, and a DXGI adapter index 0–31. Check the reported numeric vendor and device against the intended hardware before comparing runs. This does not select a monitor.

| Mode | Work |
| --- | --- |
| generate | GPU scene generation and fence completion only |
| raw | Existing limited-range 10-bit v210 shader, staging readback and CPU copy |
| exact | Same v210 readback, XOR against the previous frame and LZ4. Every 60th frame is independent |
| verify | Separate unpaced exact run, including an independent decoder and byte comparison of every frame |
| hevc422 | Hardware HEVC 10-bit 4:2:2 using Y210 |
| hevc420 | Explicit 4:2:0 P010 hardware candidate. This loses chroma detail relative to v210 |
| hevc420-8 | Explicit 8-bit 4:2:0 NV12 hardware candidate with PQ. Integrated Intel GPU and hdr only |
| vpl422, vpl420, vpl420-8 | Intel oneVPL capability query for Y210, P010 or NV12. Nothing is encoded or timed |

hevc420-8 uses the same HDR source as the 10-bit modes and quantizes it once to 8-bit limited range. It runs only if DXCore reports the selected Intel adapter as integrated hardware. An unknown answer stops the run. No other mode switches to 8 bits. Its report is labeled pq_8bit with hdr10 0. Do not count it as HDR10, and expect possible banding until a separate visual comparison.

The query modes accept only `hdr 10 ADAPTER`, without rates. The 10 is a fixed placeholder, not a duration. They need an Intel adapter, and vpl420-8 needs an integrated one. Only an existing trusted runtime is used. Nothing is installed.

~~~powershell
.\Measure-Compression.ps1 -Mode hevc420-8 -Adapter 0
.\Measure-Compression.ps1 -Mode vpl422 -Adapter 0
~~~

Start with 10 seconds per mode. Continue to 180 only for stable candidates. Each run uses 1920×1200 and 600 or 10,800 frames. Five scenes of equal duration cover HUD text, dark gradients, scrolling motion, noise and particles, and cuts. Verify runs the same count without the 60 Hz pacing constraint. Keep its CPU time, wall time and burst measurements separate. Use exact to evaluate performance.

The optional script's -SampleGpu switch polls Windows GPU engine and memory counters for the child process about once a second. It adds work and can miss activity charged to a driver or another process. Use it in a separate diagnostic run and treat unavailable or absent counters as unknown. Record power mode, clocks, driver, temperature and competing processes separately where available. A process peak working set includes driver and runtime costs. It is distinct from the 256 MiB probe allocation budget.

## Reading the results

For timed modes, require exit code 0, status ok, full_count_within_deadline 1 and every index exactly once. With missing output, a timeout, unsupported hardware or any error, keep the result as incomplete. CPU seconds cover user and kernel time of this process during the measured loop, with -1 for unavailable. The µs columns are relative to the local trial clock. Time to observed completion includes scheduling, preparation and all earlier work. The test polls encoder events between submissions and timestamps packet collection before shutdown. Their measured latency is an upper bound. Do not directly attribute the difference to encoding time.

The one- and ten-second maxima use rolling output windows. Supply both optional integer rates to model a constant-rate payload queue. Use the lowest rolling ten-second Mbps from a separate, authorized speed test and a positive allowance for PCM, headers and other costs. For example, 600 and 20 give 400 Mbps of payload budget after retaining 30% headroom. Repeat the calculation with the one-second low as a stress case. The model reports peak queue bytes, residual bytes at last output, and worst due-to-transmission time in µs. A rate over budget or more than 500 ms of modeled delay fails the estimate. There is no network test inside this command. Without rates there is no network verdict.

The Media Foundation probe requests hardware on the selected adapter, nominal 100 Mbps, low latency, a 60-frame GOP and no B frames. The driver may ignore optional settings. No automatic software, adapter, chroma or SDR fallback. A missing encoder, unsupported GPU view or rejected profile can prevent a run even if the GPU supports another encoding API. Output header checks cover HEVC frame size, profile, depth, chroma and color information, with complete color signaling required for HDR. Check [HEVC diagnostic fields](hevc-fields.md) for the evidence source. In automatic selection a sequence header alone can satisfy the check, but only in-band evidence confirms that the stream itself carries the signal. The [oneVPL query](vpl-query.md) checks support only. Packet byte counts exclude out-of-band setup and transport metadata. No video file is saved.

HEVC reports add numeric diagnostics as further `#` lines, also after a failure. They separate the requested, negotiated and delivered formats and keep the original result codes. source_input_requested_output_bits lists the source, encoder input and requested output depth. The delivered depth is in the diagnostics. A diagnostics_valid value of 0 means that the evidence is missing, incomplete or malformed, and the run cannot pass.

A query succeeds with exit code 0 and status query_supported. It reports query_only 1 and timed_test 0, with the column header but no rows. Any other status names what was unsupported or could not be verified. Support in a query proves neither HDR output nor speed. Exit codes other than 0 are:

| Code | Meaning |
| --- | --- |
| 1 | The run or query failed. The status line names the reason |
| 2 | Invalid arguments. No report |
| 3 | Standard output is not redirected |
| 4 | The shader self-test failed |
| 5 | Media Foundation is unavailable |
| 6 | Work ended, but the report did not meet every requirement |
| 7 | Internal error before a result |

**A successful run measures local feasibility only.** It does not prove that a game will maintain its frame rate or that HEVC is visually lossless. Real hardware, game workload, blind comparisons against v210, network and OBS A/V tests remain separate. Never count an unsupported or partial trial as a pass.

## Source

The exact codec uses the upstream [LZ4 v1.10.0 library](https://github.com/lz4/lz4/tree/ebb370ca83af193212df4dcbadcc5d87bc0de2f0/lib) compiled into the executable. See the [BSD license](../third_party/lz4/LICENSE). The executable includes the license as Windows resource 411.

## Intel 4:2:0 experiments in build 43

Choose a single hardware entry for one trial. Start with a short measurement.

~~~powershell
.\Measure-Compression.ps1 -Mode hevc420 -Candidate 1 -Adapter 0
~~~

Use an index from 0 to 31 within the current enumeration. The first entry is 0. The option requires HDR and either hevc420 (P010) or hevc420-8 (NV12 on an integrated Intel GPU). Omit the option for the previous automatic selection. The probe never cycles to another entry after a fixed selection. See [candidate evidence](hevc-fields.md) for the distinction between entry and attempt. An initial in-band SPS is required for fixed candidates, including after a format change. Each subsequent SPS must agree.

After a successful short trial you can check one synthetic picture separately.

~~~powershell
.\Measure-Compression.ps1 -Mode hevc420 -Candidate 1 -Pixels
~~~

This uses a single 1920×1200 test pattern in memory. Leave seconds at the default 10, which acts as a placeholder. Omit rates and GPU sampling. No timing rows or throughput estimate are produced. An absent decoder, an incomplete access unit or an unproven output layout leaves the pixel comparison unresolved. A measured error is independent of visual acceptance.

Only schedule a 180-second comparison after a successful 600-frame signal check. A fixed 180-second run also checks a separate picture before timing. It opens the selected encoder again and requires a matching identity within that process. A change or an unconfirmed match prevents the timed phase. The full run includes the final drain and checks 10,800 pictures. Compare like-for-like against generate, raw and exact. CPU timing covers the timed run. Peak working set and optional process counters can include startup and preflight.

The [oneVPL stage trace](vpl-trace.md) belongs to a separate support query. Use the supplied script to retain both streams and the exit code, including if the query fails. For manual redirection use a separate new stderr file. Stop the series on a crash, device loss or timeout. Never infer a module or a root cause from a stage alone.
