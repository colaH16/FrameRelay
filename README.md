<a href="https://dev.cola16.app/#framerelay"><img src="windows/FrameRelay.svg" width="96" height="96" alt="FrameRelay"></a>

# FrameRelay

A Beam-based alternative to NDI Screen Capture for streaming HDR video and 7.1 surround audio from Windows to OBS on macOS.

[FrameRelay · Project overview (cola16)](https://dev.cola16.app/#framerelay)

**Experimental build.** This project pairs a Windows tray application with an Apple Silicon OBS input source. The Windows sender captures the primary desktop and the default playback device. It does not require OBS on Windows. The pair uses a dedicated TCP protocol and cannot connect to stock NDI or Beam receivers.

Windows 0.1.39 build 45 includes an [offline synthetic compression probe](docs/compression-test.md) with HEVC signal checks.
Its Intel oneVPL queries are [disabled in this build](docs/vpl-query.md) and leave support unknown.
The probe runs only on explicit request. The usual sender continues to send uncompressed media.

See [Windows build verification](docs/windows-artifacts.md) and [private symbols](docs/private-symbols.md).

## Before you start

Use only a trusted, isolated LAN. The stream includes the whole primary desktop and system playback audio. It is unencrypted. Address filtering and the protocol greeting do not authenticate devices. Do not forward the selected TCP port (default 42110) to the internet. If a firewall rule is needed, limit inbound access to the sender app, dedicated interface and receiver address.

- Windows x64 with a non-rotated HDR10 or SDR primary display, DXGI desktop duplication and a Direct3D 11 GPU. The default playback endpoint can expose a 48 kHz float mix in stereo, 5.1 or 7.1 surround. A virtual device exposing only stereo sends two channels. If audio is missing, unsupported or lost, video continues. Build 45 follows the default playback device automatically. On older senders, hide and show the source after changing audio devices.
- An Apple Silicon Mac with OBS Studio 33. For HDR recording use P010, Rec. 2100 (PQ), Limited. For SDR use Rec. 709. Match audio channels to the Windows mix. Match the OBS canvas and frame rate to the incoming signal to avoid scaling or frame conversion.
- An isolated wired LAN with manually configured private IPv4 addresses on the same subnet. Use the same pair at each end.

## Connecting on the same TCP port

Build 36 uses **42110** when no port was saved. Set the same number in Windows settings and in each OBS source. Change it outside recordings because reconnecting interrupts video and audio. Port changes are local to each device. The Mac can save its destination while the sender is offline.

- Choose a decimal port from 1024 through 49151. To connect to an older build, manually select **52110** on the newer end. Windows may reserve this legacy port. Neither end searches for a fallback.
- For one Windows launch, use `FrameRelay.exe --port 42110`. The override takes priority over the saved port for that process. Exit any existing sender first. Use the settings window for persistent changes.
- If Windows reports a port in use or access denied, choose a free port on both devices. If desktop capture reports access denied, a lock or secure desktop may be active. Return to the normal desktop and allow the sender to retry.

## Try a build

1. In **Actions → Windows sender**, download a successful run's Windows x64 artifact. Extract the EXE and launch it. Set **This Windows PC**, **Allowed Mac**, **Format selection (Mbps)** and **Target FPS**, then click **Save and listen**. The tray icon opens settings and status. To start automatically, put the EXE in a permanent location and select **Start at sign-in**. The checkbox takes effect immediately for the current Windows user, independently of Save and listen. A manual startup entry is left alone and prevents creating a duplicate. If the EXE moves, check the option again in the new location. The checkbox manages the shortcut. Windows Startup apps can independently disable it. Settings are saved for the current Windows account.
2. With OBS closed, place the locally built `FrameRelay.plugin` in `~/Library/Application Support/obs-studio/plugins/`. Local builds are ad-hoc signed. Check the release notes for the signature of distributed builds. Use a local build if macOS blocks a downloaded bundle.
3. In OBS, add a **FrameRelay** source. Fill in the local Mac and Windows sender addresses. Put the source on the active program scene. A hidden source or a properties preview alone should not start capture. Check source properties for errors. The source reports incoming color and audio independently. Differences from OBS output settings trigger a warning without blocking the connection. OBS may convert color or remix audio. FrameRelay never changes your OBS settings.
4. Play known material and a channel identification signal for the selected speaker layout. Verify the channel meters and a short local recording. Hiding the source should release desktop capture on Windows. The sender transmits static desktops at the stream cadence by repeating the most recent image.

To stop, choose **Exit** from the tray. To remove, delete the startup item and EXE, remove the source and quit OBS before removing the plugin. The Windows settings live in `HKCU\\Software\\FrameRelay`.

## Recover audio or video (build 45)

Windows follows the default console playback device, even when the replacement has the same number of channels. Changing the mix or unplugging the device can leave a gap in the recording. If playback is unavailable or unsupported, check the Windows default output and its shared mix. The sender retries automatically. Silence alone does not trigger a restart. Check the incoming channels under **Receiving** separately from the Windows device snapshot and the OBS output mixer.

With both ends on build 45, **Save and listen** also allows the configured Mac to request two one-time actions over the existing connection. Open the active source properties and finish pending edits or tests first.

- **Reconnect audio** reopens playback loopback. Check for fresh audio while the video continues.
- **Reconnect video** rebuilds the current capture. Check for a fresh image and continued audio. App capture still protects the desktop during an app failure. Windows refuses manual video reconnects during a sender frame trace to preserve its timing data. Receiver diagnostics are unaffected.

Each button acts immediately and may interrupt the chosen medium. Neither saves settings. Wait for the result. An accepted request can still fail, and an unconfirmed request may have run. Check the stream before trying again. The plugin does not replay the request on reconnect. Network loss or display mode changes can still interrupt both media.

## Choose which captures include the pointer (build 37)

With both ends updated, open **Edit Windows settings** in OBS source properties. Set the desktop (DXGI) and application (WGC) pointer options independently, then click **Save and apply to Windows**. Windows remembers both settings. With no saved preferences, desktop capture includes the separate system pointer and app capture excludes it. The active capture method determines which option applies. Changing the active option can briefly interrupt video.

The pointer becomes part of the transmitted image, including recordings and broadcasts. A game-drawn cursor or a pointer already embedded in the desktop pixels can remain visible even when disabled. If the system does not support pointer control or it fails, check the status in OBS and verify the image before recording. Hiding the pointer is not a privacy guarantee. These controls do not send mouse input.

Test with a static desktop. Move the pointer across text, screen edges and a resize handle, then switch to a fullscreen or borderless app. Check each setting separately and repeat after restarting the sender. Keep these settings the same when comparing performance.

## Compare capture modes (build 10 and later)

In the Windows tray, set **Use app capture for fullscreen and borderless windows** and click **Save and listen**. On a connected Mac with both ends updated, use **Edit Windows settings** in the FrameRelay source properties and **Save and apply to Windows**. This changes the same saved Windows preference. Existing installations start with the option on. Saving a new record migrates Windows settings. Downgrading the EXE may require entering the addresses and rates again.

- **On** uses app capture for fullscreen and borderless windows filling the primary monitor.
- **Off** always sends the primary display, including other windows, notifications and separate overlays.
- **Capture mode** reports the actual source independently of the preference. Look for **Display (DXGI)** or **Application (WGC)**. Waiting and Retrying indicate a transition or failure. Unavailable means no current report, including on older senders and during speed tests. Panel updates pause while editing to preserve drafts.

Windows build 11 and later report the failure stage under **Transmission** and in the existing macOS build 10 source status. For example, **setup - Item size** compares the window capture size with the stream size. **First frame timeout** means no completed frame was ready within three seconds. If Windows returns an HRESULT during capture setup or polling, include the code when reporting the problem. The diagnostic uses fixed labels and numbers and can appear in the OBS log. It omits window titles, paths, and process IDs. Retrying keeps the desktop hidden while app capture is unavailable. Switching the option off explicitly shares your display.

Windows build 12 keeps the original client pixels when a fullscreen window includes extra borders. The sender checks the window coordinates against the capture size and copies the game area without scaling. If the boundaries cannot be verified, video pauses and retries. To test, start the game directly in borderless mode with app capture enabled. Check all four edges, the reported **Application (WGC)** mode and the absence of any separate crosshair in OBS before changing display modes.

For comparison, use the same game replay, display settings, send FPS and format. Wait for the reported source to settle after each change. Compare game frame times and GPU and CPU load alongside received FPS and skipped video ticks. Both fullscreen modes follow the switch in this test build.

### Automatic fullscreen capture (Windows build 9 and later)

When app capture is enabled and the foreground app fills the primary monitor, **Fullscreen app** in the tray means Windows Graphics Capture is capturing that window. A crosshair drawn in a separate overlay window should disappear from the stream. Graphics drawn inside the app remain visible. The sender never sends a window list, title or path. Build 9 works with the build 8 Mac plugin.

Ordinary windows and normal maximized apps use **Display**. **Switching to another ordinary app on the primary monitor, minimizing or quitting the game can expose the entire desktop again**, including notifications and overlays. Focusing the secondary monitor or a transient overlay should leave the fullscreen source alone. Automatic detection is not a privacy boundary.

If window capture fails, video pauses and retries while the app stays fullscreen. System playback audio continues independently. Check the tray and OBS for status. Exclusive fullscreen, protected content or graphics drivers can still produce a black picture. Test borderless fullscreen and inspect the recording before relying on overlay exclusion.

## Identify the running sender

Left-click the Windows tray icon to see the running version, build and wire protocol. The tooltip and right-click menu also show the build. Local builds use the label `local`. Exit a running copy before starting an updated EXE. Only one sender can run per login session.

Opening the window reads the primary display mode and the default playback mix once, even while waiting for OBS. This does not start capture. The **Transmission** section reports the active mode or a reason the sender is waiting. Display refresh rate (Hz) and target send rate (FPS) are separate. A device read failure leaves the sender and settings available. Click the tray icon again to refresh.

The FrameRelay source properties in OBS show the version and build of the loaded Mac plugin, including while disconnected or running a speed test. Restart OBS after replacing a plugin. Build 5 (0.1.1) uses the same app build number on both platforms. The Actions run number identifies a CI job separately.

## FrameRelay Monitor (Mac build 30)

Open **Docks → FrameRelay Monitor**. Select a source if several exist. Drag the title bar to float or dock the panel. Closing it stops the UI timer and leaves reception and any running diagnostics alone. The visible panel samples the selected receiver once a second. Hover over clipped values for details.

- **Start diagnostics (5 min)** and **Stop diagnostics** affect only the selected source. Check Recording, Saving, Saved or Failed and the Rows and Lost counters. Removing a selected source clears the selection, even if another source has the same name.
- **Split queue** shows video frames and audio milliseconds waiting for delivery, alongside their limits. It excludes the packet being filled, the one in delivery, TCP buffers and OBS internal buffering. A dash indicates unavailable data. Zero means an empty queue at that instant.
- Source properties place diagnostics below Windows settings and connection options and report state transitions automatically. Use **Refresh statistics** to update the numbers there. This keeps routine counter changes from rebuilding the scrollable form.

## Connection diagnostics

In the FrameRelay source properties, check **Windows Sender** for the connected sender version and **macOS OBS Plugin** for the locally loaded receiver version. The two build numbers can differ. Build 5 adds a single 48-byte sender identity reply to the protocol 4 greeting. A new sender accepts the original protocol 3 greeting from older receivers without sending extra bytes. Build 37 negotiates protocol 7 for pointer preferences. Build 45 starts with protocol 8. If an older sender closes before replying, the receiver tries 7, 6, 5, 4 and then 3 on fresh connections. Earlier protocols cannot change the saved pointer options. Protocol 5 retains FPS and Mbps controls and leaves the Windows capture preference untouched. **Windows Sender version unavailable** is expected in that case. Invalid, partial or timed-out version replies are reported as errors. Neither version display authenticates the peer.

- **Target** is the configured send rate. **Received** counts complete incoming video frames per elapsed second, including repeated images. Measure the game's FPS and OBS rendering separately.
- **Media** is the combined video and audio receive rate in decimal Mbps, including media headers. It excludes connection setup, speed tests and network overhead. Arrival bursts can exceed the format selection value.
- **Skipped video ticks** counts gaps in the sender's video sequence during this connection. A gap can occur if a send deadline is missed. It cannot establish TCP packet loss.
- The receiver computes rates about once per second. While an address edit is pending, the panel holds its text to protect your cursor. Counters continue in the background. Apply or discard edits before starting a speed test. An active test can still be cancelled. Media counters reset on disconnect, blocked media and speed tests. **Reconnects** counts successful returns after the first connection, including after a test. The latest connection error remains visible after recovery. Changing the endpoint pair resets both diagnostics.

## Adjust Windows from OBS (build 7 or later on both ends)

**Save and listen** allows the configured Mac to read Windows device names and persist FPS, Mbps, the capture option (build 10+) and both pointer preferences (build 37+) over the existing unencrypted connection. This also applies on startup with a previously saved address pair. Only use this on a trusted, isolated network. Another device using the same allowed address could have the same access.

1. Open the active FrameRelay source properties. Look for **Protocol 5**, **Protocol 6**, **Protocol 7** or **Protocol 8** and the saved Mbps and FPS. The primary display and default playback device / Windows mix are read on connection. Use **Refresh Windows devices and settings** for another snapshot. The separate **Receiving** line shows what actually arrives. A refresh does not switch the capture device.
2. Click **Edit Windows settings**. The statistics panel pauses while you edit. Adjust **Format selection (Mbps)** and **Target FPS**. Check the expected format. If neither format fits, increase Mbps or lower FPS. A blocked stream can be recovered here. Windows validates the settings again before saving.
3. Click **Save and apply to Windows**. A change can leave a gap in recorded audio and video. Build 8 removes the fixed one-second wait. When the format, FPS and capture preference stay the same, the sender keeps capturing during a remote save. Check the save result and wait for **Receiving** with the new format and frame rate. A save is independent of the OBS dialog's OK and Cancel buttons.
4. The settings survive sender and PC restarts under the same Windows account. If a reply is lost, reconnecting reads the saved values again without repeating the write. Review conflicts before applying again. The address pair, monitor mode, playback device, game and OBS output settings stay unchanged.

Remote editing is unavailable during speed tests. Older senders and receivers can still stream and run speed tests. The device labels are not stored in OBS scene settings or logged by the plugin.

## Stream settings and speed test

You can update the sender or receiver first when moving from build 4 to 5. Mac plugin build 6 keeps the same protocol and works with Windows senders 4 and 5. Windows keeps the primary display resolution and never changes its refresh rate. Choose 1–240 FPS and 1–100000 Mbps. The defaults are 60 FPS and 8000 Mbps. When a session starts, the sender tries 10-bit 4:2:2 (v210), then tightly packed 10-bit 4:2:0. If neither fits, the app reports the reason and stops media. The connection remains available for a speed test.

| Native resolution at 60 FPS | v210 video | Packed 4:2:0 video | Default selection |
| --- | ---: | ---: | --- |
| 3440 × 1440 | 6.35 Gbps | 4.46 Gbps | 4:2:2 |
| 3840 × 2160 | 10.62 Gbps | 7.46 Gbps | 4:2:0 |

**Build 8 uses Mbps only to select the format.** The calculation includes one extra frame, audio and headers. At 3440 × 1440 and 60 FPS, 6469 Mbps or higher selects 4:2:2. From 4547 through 6468 Mbps the sender selects 4:2:0. A lower value blocks media. Once streaming, traffic can exceed the selection value. Network timeouts and late-frame handling still apply.

The Windows build determines this behavior. Build 7 enforces a rolling media limit and waits one second when changing active settings. Plugin 8 labels that control **Media limit (Mbps)** for sender 7. Plugin 7 always shows the old label, even with an uncapped build 8 sender.

Leave room for TCP and link overhead. Each video packet must fit within 64 MiB. Both paths use a compute shader without a video codec. The Mac expands packed 16 × 2 tiles to P010 for OBS. A target FPS does not guarantee that many distinct frames.

**Run the speed test outside recordings.** Open the active source properties and click **Prepare 180-second speed test**, then confirm within 10 seconds. If the confirmation expires, prepare again. Audio and video stop while the sender transmits uncapped test data on the same connection. The Mac shows the overall average, slowest second and lowest ten-second moving average (one-second steps). **Cancel speed test** ends the test early and marks it incomplete. On completion or cancellation, the source reconnects with the previous settings. No bandwidth setting is changed.

## Build and test

Windows uses MSVC, CMake and the Windows SDK. From a Visual Studio developer shell run

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The test runner compiles the eight embedded HDR/SDR and chroma shader variants without opening a display and checks audio layout and packet validation. Live capture, device changes and game performance need Windows hardware.

For macOS use Xcode command line tools, a matching OBS source tree (tested with 33.1.0-beta1), SIMDe headers (tested with 0.8.2) and an installed OBS.app. Set FR_QT_ROOT to the matching OBS Qt SDK root (tested with obs-deps macos-deps-qt6-2026-10-23-universal, Qt 6.11.1). The SDK provides headers under lib/QtCore.framework and its peers. At runtime the plugin uses the Qt frameworks shipped with OBS. Run from this repository with the paths adjusted to your system.

```sh
export FR_QT_ROOT="/path/to/extracted/qt-sdk"
mac/build.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
tests/obs-loopback.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
```

The loopback test uses TCP 42110 on localhost, creates its own libobs context and checks PQ or SDR levels, independent channels and disconnect. It does not install a source into an existing OBS configuration. The reported unique-frame count distinguishes repeated pixels from actual frame updates.

Set `FR_PACKED=1` before the loopback command to test packed 4:2:0. Add `FR_SPEED=1` for a 180-second throttled synthetic stream, or `FR_CANCEL=1` to exercise cancellation and reconnection. These runs do not measure LAN capacity.

For the video and audio matrix, run the loopback script with `FR_CHANNELS=2`, `6`, `8` or `0` (no audio), with and without `FR_SDR=1`. Use `FR_OBS71=1 FR_CHANNELS=2` for stereo into a 7.1 profile. Use `FR_MISMATCH=1` for HDR and 7.1 into SDR stereo. The latter checks continued output and a warning, without asserting a particular tone map or downmix.

Run `FR_CONTROL=1 FR_RECONNECT=1` to exercise protocol 8 recovery. Run `FR_CONTROL=1` separately for a simulated protocol 7 sender, including rejected edits, recovery from a blocked stream, response loss and speed test cancellation. Add `FR_BUILD18=1` to test protocol 6, `FR_BUILD9=1` to test protocol 5, or `FR_BUILD7=1` to check the older sender label and restart behavior.

Set `FR_LEGACY=1` for a protocol 3 sender and optionally `FR_RST=1` for a reset instead of an orderly close. Run `FR_ERRORS=1` separately to test a partial or malformed identity, a timeout and a successful reconnect. These cases use local synthetic media.

## Credits

The raw video plane layout and asynchronous delivery design are adapted from [YorVeX/xObsBeam](https://github.com/YorVeX/xObsBeam). See [the upstream MIT notice](LICENSE-Beam). FrameRelay uses its own sender, stream headers and native receiver. It is an independent project.

## Window capture and optional sender profiling (Windows build 14)

With app capture active, an arrival can wake the final timer wait once. The
capture thread keeps one candidate, checks for newer frames at the scheduled
tick, and submits at most one image to the GPU. The deadline stays fixed.
The callback signals availability and, while profiling, counts arrival intervals.
If notifications cannot be registered
the scheduled poll still runs. These rules also apply with profiling off.

Exit any running sender, then launch `./FrameRelay.exe --profile` in PowerShell.
The flag applies only to that process. Launch normally to turn profiling off.
Use the same settings and OBS receiver. No OBS update or game hook is needed.
Each profiled launch attempts to create a separate CSV under
`%LOCALAPPDATA%\FrameRelay\Diagnostics`. Exit via the tray to drain pending rows.
If the writer cannot create or write the file, streaming continues. Check for a
new CSV before testing. The file grows during profiling, so exit when finished.
Keep the file local and remove it after analysis if desired.

### Updating the development cask

Quit OBS before first install, when upgrading **from Build 20 or earlier**, or when switching channels. Run `brew upgrade --cask framerelay@dev`. Homebrew uses the installed cask's removal rules. Automatic waiting starts on upgrades **from Build 21**.

The plugin publishes only local output activity through a per-process file lock. The signed `FrameRelayUpgrade.app` helper stays in Homebrew's staging directory. It waits for OBS to close or report idle twice, about two seconds apart. Each observation requires a fresh response from the OBS main thread. Recording (including pause), streaming, replay buffer, virtual camera, multiple instances and unknown status keep it waiting. Close OBS yourself if its status remains unavailable. There is no forced quit or recording timeout. Unattended upgrades may also wait. Stop any third-party plugin outputs separately, since the checks cover OBS frontend outputs.

After the last idle check, Homebrew handles the normal quit separately. Keep outputs stopped and avoid relaunching OBS until the command finishes. If OBS stays open, close it when ready or cancel the wait with Ctrl-C. A second check waits for exit before replacement. The same removal checks apply to uninstall and reinstall. On successful upgrade Homebrew attempts to reopen OBS by bundle ID only if its quit succeeded. If reopening fails, start OBS manually. On installation errors check Homebrew's rollback result and the installed build before reopening.

### Mac receiver experiment (plugin build 19 and later)

In development build 28, every source requests **Split**, **User Initiated**
receiver priority and **large buffers** on its first connection. This includes
sources in existing scenes when OBS starts. Check the active settings in source
properties. Older builds through 24 start in Inline.

You can turn off each option for comparison. Choices survive ordinary reconnects
and speed tests on that source. Recreating a source or restarting OBS restores
the three requests. Diagnostics remain off until started manually. The plugin
does not change Windows launch options. Keep those fixed when comparing paths.

- **Inline** reads and delivers each packet on one worker.
- **Split** moves conversion and OBS delivery to a separate worker.
  **Switch to Inline and reconnect** restores the baseline. Switching back
  to Split requests raised priority and large buffers again in one reconnect.
  Both buttons take effect immediately, even if you later cancel Properties.
  **Switch only between recordings. Reconnecting interrupts picture and sound.**
  Finish edits, diagnostics and speed tests before switching.
- Check **Requested** and **Active** while receiving. Split counts delivered
  and discarded packets, waits and wait times over this source's lifetime.
  A failed setup or stalled delivery falls back to Inline after safe shutdown.
  An in-flight OBS callback must return before reconnection is possible.
  Record any fallback as a failed experiment.

Split maintains wire order and sender timestamps. It waits for room when the
bounded queue fills. This can slow the sender. A change of session may discard
pending packets. With normal buffers, up to three 3440×1440 v210 payloads use about 38 MiB per source.
The plugin caps its media payload and conversion buffers across sources at
960 MB. OBS, driver, thread and allocator memory are separate.

For comparisons, keep display mode, audio, scene, recording load and sender
settings fixed. Compare the two paths first with receiver diagnostics off.
Check recording continuity and sound sync separately. A successful OBS call
does not guarantee a frame in the recording.

### Compare Split receiver priority (Mac build 23 and later)

Wait for **Active Split**. For a baseline, use **Restore normal receiver
priority and reconnect** if needed and check **Receiver priority · Normal**.
Between recordings, choose
**Raise receiver priority and reconnect**. Both priority
buttons reconnect immediately, interrupting video and sound. Finish edits,
remote requests, diagnostics and speed tests before changing priority.

**User Initiated request confirmed** means the reader verified the requested
macOS QoS. Scheduling, CPU selection and fewer missed frames are not guaranteed.
Both Split variants use a connection-scoped network reader. The connection
owner waits for it. Delivery starts before any priority change. The reader
restores its original request before processing control or speed-test data.
A failed restoration retires that reader. If a request fails, check the
status and toggle back to normal before retrying. The choice survives ordinary
reconnects but clears on Inline, fallback to Inline, source recreation or restart.
Changing priority does not alter the sender, TCP buffers or delivery queue limits.

For isolated loopback testing, add `FR_SPLIT=1 FR_QOS=1 FR_TRACE=1` to
the test command. Exercise failed requests or failed restoration with the
test-only build by adding `FR_TEST_FALLBACK=1` and either
`FR_QOS_APPLY_FAIL=1` or `FR_QOS_RESTORE_FAIL=1`.

### Compare larger buffers (experimental, build 24)

Larger buffers are off by default on both ends. The Windows and Mac options
are independent and are never saved. Use Windows build 24 or later and Mac build
24, and keep the same builds for every run, including the automatic baseline.

**Windows send buffer.** Exit the running sender, then launch one of these
from PowerShell.

| Command | Send buffer |
|---|---|
| `./FrameRelay.exe --profile` | Windows automatic (baseline) |
| `./FrameRelay.exe --profile --send-buffer-mib 32` | Request 32 MiB |
| `./FrameRelay.exe --profile --send-buffer-mib 128` | Request 128 MiB |
| `./FrameRelay.exe --profile --send-buffer-mib 256` | Request 256 MiB |

Only these sizes are accepted. The option requires `--profile` and follows
any WGC interval, pool or probe option. After the size you may add one
readback option for live capture. Put any live WGC notification (build 29)
and GPU (build 28) trace options just before the final `--frame-trace`
as shown below. Use the same interval, pool or probe option in the baseline.
The sender window shows the requested and effective size once a Mac
connects. If Windows rejects the size or reports a smaller one, the sender
closes that connection and uses automatic buffering until it exits. The Mac
reconnects by itself. Treat that run as failed and restart the sender to retry.

**Mac buffers.** Wait for **Active Split**. Build 28 requests large buffers
at startup. To re-enable them manually between recordings, choose
**Use large buffers and reconnect**. This requests an 8 MiB TCP receive buffer and raises the Split queue limit from
one waiting video frame and 100 ms of audio to 36 frames and 700 ms (33,600 audio
frames) in Mac 0.1.34 Build 40.

The 36 video frames span 600 ms at 60 fps. The receiver starts delivering immediately.
A backlog builds only while delivery falls behind. Video and audio share one FIFO and keep the sender timestamps. Reaching
either limit makes the reader wait.

- Check **Queue active** and **Actual receive buffer** separately. macOS may
  grant less than 8 MiB even with the larger queue active. Build 28 marks a
  reduced grant and shows both sizes. Pending values are unconfirmed.
- **Failed, reverted to normal** gives the reason. The source retries with
  normal Split buffers and tries large buffers again only when you click.
  A stalled delivery still falls back to Inline.
- **Restore normal buffers and reconnect** returns to the baseline. The choice
  survives ordinary reconnects and clears on Inline, source recreation or an
  OBS restart.

**Run the comparison.**

1. Record a baseline with Windows automatic buffering and normal Split buffers.
2. Change one end at a time, starting with 32 MiB on Windows. Try 128 and 256
   only if the smaller size leaves a question open. Test both ends together last.
3. After every restart or reconnect, confirm the status on both ends. Then allow
   the same warmup each time, for example one minute, before starting receiver
   diagnostics. Mac payload memory is allocated on first use, so a later backlog
   can still allocate. Check `grow_ns` for this.
4. Use a separate Mac trace for each configuration. Keep scene, FPS, format,
   recording load and receiver priority fixed. Repeat the baseline at the end to
   expose drift.

**Read the metadata with care.**

- Windows `sndbuf_requested_bytes` is the requested capacity and
  `sndbuf_effective_bytes` the size Windows reported. Neither shows bytes in use.
  `sndbuf_state` is 0 for automatic, 1 for applied and 2 for automatic after a
  failure. Exclude state 2.
- Windows `video_repeat` is 0 for a fresh readback, 1 for a repeat of the last
  buffer and blank for audio. It does not compare picture content.
- Windows `inflight_*` and `sndwnd_*` are TCP snapshots before and after a write.
  They can miss peaks and are only a proxy for send buffer occupancy.
- Mac `high_video`, `high_audio_frames` and `high_bytes` are exact peaks of the
  Split queue for one recording and connection. They exclude the packet being
  delivered, the packet being read and data in the TCP receive buffer.
- `saturated_*` counts packets that waited for room and their wait time.
  `drain_*` covers waits at control or format changes. Both are cumulative, so
  do not add rows together.
- `pair_traces.py` lists each matched run under `pairing.runs[].observed`. This
  covers both ends' settings, fresh and repeated video, peak in-flight bytes
  (proxy only), sampled Mac unread bytes and the Split queue peaks. The queue
  peaks count from the start of the recording on that connection, so they can
  predate the run.
- The script warns and sets `by_mode` and `video_sampling` to null if matched
  packets mix Windows send buffer or Mac `large_buffers` settings, or if a request
  failed or is unconfirmed. This includes `sndbuf_state` 2 and a large Mac mode
  whose sampled `rcvbuf_bytes` is missing or below 8 MiB. Older traces without
  these columns are labeled `legacy` and still compared.

**Memory and risks.** The Windows size is a requested capacity, not a guaranteed
memory cap. Actual system memory use can differ. On the Mac, payloads grow on
first use. Up to 38 video payloads per source can be allocated, about 479 MiB at
3440×1440 v210 or 802 MiB at 3840×2160 v210. Audio, conversion and the TCP
buffer are extra. All sources share the plugin cap of 960,000,000 bytes, so several
sources can exhaust it. A source that cannot allocate with large buffers uses the
existing fallback to normal buffers. This cannot guarantee enough room if other
sources still hold the memory. Memory from a past backlog stays allocated until
the session ends. A larger queue can hide a slow stage and add delay without
raising sustained throughput. Pending Mac packets are discarded on disconnect.
Stop if memory pressure, audio sync or recording continuity gets worse. To undo
everything, restore normal buffers on the Mac and relaunch Windows without options.

### Retry a late readback (experimental, Windows build 25)

`--retry-readback` is off by default, never saved and works with or without
profiling. The Mac plugin is unchanged. Exit the running sender, then compare

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback
```

Use the switch alone for a run without a CSV. With `--profile`, put it first,
last or directly before `--send-buffer-mib`. Probes reject it. It acts only on
live app capture (WGC) with a target of exactly 60 FPS and never affects
desktop capture or the first frame.

If a tick would repeat the previous image while GPU work from an earlier tick is
unfinished, the sender checks those older slots once more after the usual audio
service, newest first. It skips the slot submitted in the same tick. It adds no
wait, capture, GPU submission or flush. The check is skipped with less than 10 ms
left before the next scheduled tick. The source is verified again before
sending, and an error pauses and retries app capture as usual.

The summary CSV gains twelve columns at the end. `readback_retry_enabled` is 1 when
active, 0 when off or not at 60 FPS, and blank if the row has no live WGC tick
that reached this decision. The rest are blank unless it is 1. A zero is a
measured count.

- `readback_no_prior` counts ticks without a new frame and without older work.
- `readback_prior_busy` counts ticks whose normal pass found only unfinished
  older work. It equals `readback_retry_success` + `readback_retry_busy` +
  `readback_retry_deadline` + `readback_retry_error`.
- `readback_retry_n`, `_mean_ns` and `_max_ns` time the attempts, including the
  image copy. Skipped checks are not timed. `map_*` and `memcpy_*` include the
  same work, so do not add them. `map_busy` can count a slot twice in one tick.
- `readback_retry_sent_ticks` lists up to eight video sequence numbers per
  row separated by `|`. Each identifies a retry that passed the final source
  check and was sent. `readback_retry_sent_omitted` counts additional ones.
  Match by stream and sequence to check the following tick in the packet
  trace. Report gaps, missing samples and omitted entries separately.

In a WGC row with the option active, `repeat_sent` equals `readback_no_prior` +
`readback_retry_busy` + `readback_retry_deadline`. `fresh_sent` includes
`readback_retry_success`, so subtract it for frames found by the normal pass.
`ticks` is `fresh_sent` + `repeat_sent`. A success also updates `collected`,
`discarded`, `last_collected_id` and the packet trace (`video_repeat` 0), and is
not counted in `gpu_wait_ticks`. Errors appear in blocked rows. A tick
whose source changed after the check appears in a waiting row and was not sent.
`missed_ticks` are skipped slots with no retry decision. Never add them to these
counts.

**Limits.** A success means only that older work finished by the second check. The
frame might otherwise have arrived one tick later, so compare `fresh_sent`,
`repeat_sent` and `missed_ticks` over whole runs, not successes alone. With no
audio to send, little time passes between the checks. The 10 ms guard limits when
a check starts, not how long the copy and video write take, so a retry can still
contribute to a missed tick.

### Delay the existing readback check (experimental, Windows builds 27 and 31)

Use a separate launch for each comparison. Exit the sender from the tray between runs.
Keep the receiver, send buffer and diagnostics the same in both runs.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-delayed --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-delayed-4ms --frame-trace
```

The first command retries immediately after audio service. The second targets
1 ms after the first miss. Build 31 adds the third option, which targets 4 ms.
For a run without diagnostics, use the chosen readback switch alone. These
switches apply to one launch and are off by default. Use only one, once, with
live capture. With `--profile`, the 4 ms option accepts `--gpu-trace baseline`
or, from build 32, `--gpu-trace fence` directly before the final `--frame-trace`.
It rejects `--wgc-trace` and probes. See
[GPU completion tracing](#trace-gpu-completion-for-wgc-experimental-windows-build-28)
for an example. The receiver needs no update.

In live 60 FPS WGC capture, each delayed mode can wait once when the first
readback found no ready image, there is a previous image to send, and both an
older job and a new submission are pending. Audio service counts toward that interval. The retry still checks only
older jobs. With only older work, it uses the immediate policy. With no older
work it skips the retry.

Waiting requires time for the remaining interval plus 10 ms for the usual
guard and 0.5 ms of extra margin. If there is too little time to wait or the
timer fails, the normal guard still applies. The 4 ms mode uses a timer
timeout of the requested wait rounded up to whole milliseconds plus 1 ms,
capped at 5 ms. The 1 ms mode keeps its 2 ms timeout. The sender checks the remaining
time again before retrying. Windows can wake the thread late. Neither the
actual delay nor the time needed to copy and send the frame is guaranteed.
The scheduled timestamps stay fixed. Compare full-run repeats, the following
tick, skipped slots, game performance and audio continuity before drawing
conclusions from a successful retry.

Build 27 appends the following diagnostics. Existing columns keep their positions.

- CSV `readback_retry_mode` and frame trace `retry_mode` use 0 for off,
  1 for immediate, 2 for 1 ms, 3 for 4 ms and 4 for paired 4 ms. Blank means the decision was not reached.
- `readback_eligible` counts ticks that meet the same work criteria in each
  active mode, before checking the time budget. Compare `readback_eligible_sent`
  with `readback_eligible_success` to distinguish local writes from readbacks.
  Use the per-tick `retry_eligible` flag to inspect the matching source IDs.
- In the frame trace, `retry_delay_state` is blank without a delay decision.
  Values are 1 no current submission, 2 interval already elapsed, 3 insufficient
  margin to wait, 4 timer signalled, 5 timeout, 6 timer failure and 7 stopped.
  A timeout can return early. Analyze state 5 separately from signalled waits
  when evaluating either delay target. Check `retry_result` to see if the retry ran.
- `retry_due_ns` is the next scheduled tick. `miss_to_retry_ns` includes
  audio service and any wait up to the retry decision. `retry_slack_ns` is
  the signed time left at that decision. The CSV clamps negative slack to zero.
  The interval and slack summaries include deadline skips.
- `retry_wait_requested_ns`, `retry_wait_ns` and `retry_wait_oversleep_ns`
  show requested time, elapsed time and any excess. These values are blank
  without a timer attempt. The CSV groups these under `readback_wait*`.
  The existing `retry_ns` excludes the timer wait.

### Trace every video tick (experimental, Windows build 26)

Add `--frame-trace` once, as the last option of a valid `--profile` command.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --frame-trace
```

It applies to that process only and adds a `.frames.tsv` file beside the summary CSV
and `.packets.tsv`, whose formats do not change. The file holds numbers only and stops
at 64 MiB. Exit normally to flush it. If it cannot be written, streaming and the
other two files continue.

- Each executed tick has one row, including ticks that end early. A gap in `row` is
  log loss, counted in the next row's `lost_before`. `skipped` counts scheduling
  slots skipped from `skipped_first`. These are not log loss.
- The last line is `#end`, status, rows written and rows lost. Status is 0 for a normal
  stop, 1 for the size limit and 2 for a write failure, which can leave a
  partial line above the footer. No footer means the trace is incomplete.
- Blank means the field does not apply or the stage did not finish. Check `stage` and
  `outcome` for an interrupted stage. A measured zero is 0. -1 means unavailable, except in the signed
  columns `late_ns`, `selected_schedule_ns`, `selected_age_ns`, `retry_slack_ns` and `second_slack_ns`. An id of 0 means none.
- `outcome` is 1 fresh, 2 repeat, 3 synthetic, 4 waiting, 5 blocked, 6 reconfigure,
  7 display reset, 8 aborted, 9 partial video write, 10 video write failed before any
  byte, 11 capture failed. `stage` is the last step entered: 1 wait, 2 checks, 3 capture,
  4 audio, 5 retry, 6 source check, 7 video write, 8 status, 9 complete.
- `mode` is 0 none, 1 DXGI, 2 WGC, 3 `probe_none`, 4 `probe_wgc`. Only WGC has the
  provenance below.
- A `generation` is one window capture. Candidate ids restart in each generation, so
  always compare both. They differ from the CSV's `last_*_id`. `early_*` is the
  drain before the tick and can belong to a previous generation. `tick_*` is the
  regular one. State is 1 completed or 2 failed. Dequeued ids run from `first_id` to
  `last_id`. `choice_id` was kept, and any other dequeued or held id was replaced.
- `selected_state` is 1 valid, 2 zero, 3 future, 4 unknown. `selected_schedule_ns` is the
  Windows frame timestamp minus `slot_ns`, the tick's scheduled time.
- `dirty_*` is a copied frame waiting for submission. `overwritten_id` is one lost before it.
  `first_result` and `retry_result` are 1 nothing eligible, 2 busy, 3 skipped (deadline),
  4 success, 5 error. `discarded_id1` to `3` list the exact older readbacks dropped.
- `image_id` is the picture ready to send. `sent_id` is set only after a complete local
  write, and a repeat names the earlier frame. `invalidated` is 1 if the final source
  check rejected a ready picture and 2 if the retry failed.
- Join to packets on `stream` and `sent_ordinal` = `ordinal`. The durations from
  `timer_wait_ns` through `video_send_ns` are this tick's share of the CSV stages. They overlap.

A map result describes the state when checked. The exact GPU completion time is unknown.
A sent row confirms local socket acceptance. Verify receipt separately on the Mac.
For blocked ticks (outcome 5), `image_id` may still refer to a discarded picture.
Only outcomes 1–3 represent a complete media write. For WGC use `generation` and
`sent_id` together. Match `stream` and `tick` to packet stream and video sequence.
The Windows QPC times `due_ns`, `slot_ns` and `actual_ns` denote the expected deadline,
the selected tick's scheduled timestamp and the actual start. When present,
`retry_due_ns` is also an absolute QPC timestamp. Subtract the stream
origin (`slot_ns` minus the integer part of `tick * 1000000000 / fps`) to get
stream-relative times. Keep the Mac and Windows clocks separate.

### Trace GPU completion for WGC (experimental, Windows build 28)

Compare these commands in separate runs. Use the same scene and sender settings.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --gpu-trace baseline --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --gpu-trace fence --frame-trace
```

Place one GPU option immediately before the final `--frame-trace` on a live
`--profile` command. Synthetic probes are incompatible. Neither mode persists.
Both write a separate numeric `.gpu.tsv` for WGC with the same file stem, 64 MiB
limit and loss/footer rules as the frame trace. A run using only desktop
duplication has no WGC jobs. Keep these local files private.

Baseline (arm 1) records submissions, existing GPU samples and readback
attempts. Fence (arm 2) also asks D3D11 to signal after the staging copy,
before the usual Flush. An independent observer records when it sees completion.
Compare the two modes for observer overhead before interpreting the results.

Join by run, `stream`, `generation` and `job`. Use `submit_tick` for the
submission and `tick` for the event's reporting turn. Slots can be reused.
A new source image need not be submitted on the tick that copied it.
Within a generation, match `candidate_id` against `submitted_id`, `image_id`
and `sent_id` in `.frames.tsv` to check selection, repetition and transmission.

| kind | Event | Interpretation |
| --- | --- | --- |
| 1 | Open | Check arm and fence availability for this generation. |
| 2 | Submit | `begin_qpc_ns` is entry to submission, `flush_qpc_ns` and `end_qpc_ns` bracket Flush. `source_copy_qpc_ns` may be on an earlier tick. |
| 3 | Map | Pass 1 is the initial read, 2 the retry and 3 the optional paired read (build 33). Results 1–3 mean success, busy or error. |
| 4 | Discard | Result 1 means a newer result won, 2 means capture closed. |
| 5 | Fence | Result 1 means observed, 2 device removed, 3 unknown on shutdown. `fence_batch` counts jobs seen together. |
| 6 | GPU sample | Use only result 1 and a valid `gpu_hz`. Other results mean disjoint, invalid, failed, unavailable or outstanding, in that order. |
| 7 | Close | Check totals, unresolved jobs, overflows and errors before reporting coverage. |

For a successful observation, subtract the submission start from the fence
row's `end_qpc_ns`. This upper bound includes notification and scheduling
delay. A successful Map can be earlier. Report such cases separately.
For GPU samples, divide the differences of timestamp pairs 0–1, 2–3 and
4–5 by `gpu_hz` for source copy, packing and staging copy in seconds.
Keep GPU timestamps separate from CPU times. The remaining time cannot
identify GPU queue delay by itself.

Check `fence_state` on submits in the fence arm and the same codes in
the open row's `result`. Values 1–7 mean ready,
unsupported, setup failed, full, signal failed, notification failed or disabled.
Check `gpu_sample` in both arms. Values 1–5 mean sampled, not due, no
same-tick copy, skipped or unavailable. Count missing observations separately
and report the overlap between valid samples and slow reads.

State 8 means all four observer slots are in use, retiring or quarantined.
The active WGC capture uses one observer and can track 64 outstanding jobs.
An older generation may still be retiring. A slot with an unresolved
notification at timeout is quarantined for the rest of this process.
`fence_events_abandoned` counts quarantined slots across the process at capture close.
It excludes any
later timeout. Unobserved jobs can include work that finished before the
observer had a chance to run. Treat the trace as incomplete in these cases.
The GPU log has an 8,192-row queue. Exit normally after each short run and
check its footer. The fence arm adds work to the CPU submission path, so
compare the individual timestamps and game performance as well as submission
time.

Build 32 also accepts the fence arm with the 4 ms readback retry. Compare it
with the baseline arm of the same retry.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-delayed-4ms --gpu-trace baseline --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-delayed-4ms --gpu-trace fence --frame-trace
```

The retry never consults the fence. Signaling and observing it can still
affect timing. Compare runs with the same warm-up. Separate actual waits
from immediate retries when no new work was submitted.

Match each retry Map (kind 3, pass 2) to the same job's submission and
fence value in the same run, stream and generation. Use QPC timestamps
because the observer's rows may be written later. A valid fence observation
(kind 5, result 1) strictly before Map starts confirms that completion was
already observed. Count Map success (1), busy (2) and error (3) separately.
An observation at either boundary or inside the call is ambiguous. A later
or missing observation cannot establish whether the work finished before
Map. Check the frame and packet traces for actual delivery and repeats on
the next tick.

### Try a paired readback (experimental, Windows build 33)

Compare these in separate launches with the same capture settings and warm-up.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --gpu-trace fence --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-delayed-4ms --gpu-trace fence --frame-trace
```

Use `--retry-readback-pair-4ms` alone to run without diagnostics. It includes
the 4 ms delay policy, is off by default and lasts one launch. Choose only
one retry switch. Probes and the WGC notification trace are incompatible.

On a live 60 FPS WGC tick with an image to repeat, the sender must have
submitted a new job behind exactly one older job. If the 4 ms timer wakes
normally and the retry of the older job is still busy, the sender checks
for cancellation and at least 10 ms left before the next tick. Only then
can it try one more nonblocking Map on the same slot. There is no further
wait, poll loop, submission or flush. Success uses the normal frame copy
and preserves the new job. Busy keeps the previous image. Capture errors
and target changes retain the existing protections. The remaining time
check cannot guarantee that the copy and send will finish on schedule.

For mode 4, compare GPU Map passes 2 and 3 for the same tick, generation,
job, submission and slot. Measure the gap using QPC. The frame trace keeps
`retry_maps` and `retry_result` for pass 2 even when pass 3 recovers the frame.
Check the collected and sent IDs, packet ordinal, next tick and total distinct
images sent. A successful read may only move a repeat to the following tick.
Check skipped ticks, game frame times and audio gaps as well.

Only launches with the paired switch append these frame trace columns.
The CSV counts the final retry outcome once per tick and counts each Map
in the Map totals.

- `second_skip` is blank for an attempt or no older work. Codes are
  1 multiple older jobs, 2 no normal timer wake or no new submission,
  3 retry did not return busy, 4 candidate unavailable, 5 stopping,
  6 insufficient time.
- `second_start_qpc_ns` and `second_end_qpc_ns` bracket the extra read
  including the copy. Use the GPU trace for the Map duration alone.
  `second_slack_ns` is signed time left at the extra check.
- `second_result` uses the frame codes 2 busy, 4 success and 5 error.
  A skipped call has no result.

### Submit an early WGC frame (experimental, Windows build 35)

Compare these two launches with the same workload and receiver settings.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --gpu-trace fence --frame-trace
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --gpu-trace fence --frame-trace
```

The second launch enables early submission for this process only. For use
without diagnostics, run `./FrameRelay.exe --retry-readback-pair-4ms --wgc-early-submit`.
The modifier requires paired readback (mode 4). It has no effect on desktop
capture. The receiver and wire format are unchanged.

With 60 FPS app capture, a tick can send a fresh image from an earlier GPU
job but find no new window frame to process. If it leaves no work pending,
the sender can use its next existing early poll to start one job. It checks
the target and requires at least 12 ms left before the regular tick at the
copy decision. With less time, the held candidate stays available for the
normal poll. The regular poll can still submit a newer image. These two
submissions can compete with the game for GPU time. The sender adds no
extra poll, timer or queue. It does not advance the send schedule.

Compare distinct images sent and repeats over the entire run. For each
opportunity match the early candidate to the delivered ID in the same
stream and generation, check whether a newer regular image was submitted,
and inspect the next two ticks for a displaced repeat. A planned submission,
a fence notification and an image sent are different events. Check gaps,
audio continuity and game frame times before drawing conclusions.

Build 35 appends the following columns to mode 4 frame traces with and
without the modifier. Blank means the measurement was unavailable or the
step was skipped. A controlled opportunity is not a successful send.

- `pre_enabled`, `pre_eligible` and `pre_origin_tick` identify this launch,
  eligibility after the last send and the originating tick.
- `pre_skip` is blank after a submission. Reasons 1–6 are no preceding
  app send, gap, already submitted early, repeated, nonempty poll and
  remaining work. Reasons 7–11 are no early poll, different tick or
  capture, no frame, insufficient time after the poll and option off.
  Reasons 12–17 are stop, unavailable, source change, validation or
  submission failure, target mismatch and insufficient time at copy.
- `pre_drain_slack_ns` and `pre_copy_slack_ns` give remaining time after
  the poll and at the final check. `pre_begin_qpc_ns` and `pre_end_qpc_ns`
  bracket validation and the submission attempt.
- Use `pre_generation`, `pre_source_id`, `pre_source_age_ns`,
  `pre_submitted_id`, `pre_slot` and `pre_job` to distinguish the early
  job from the regular one. Its GPU events use the expected tick before
  the actual tick is known. Use the job ID to join the two traces.
- `image_pre` and `sent_pre` mark images originating from early work.
  `pre_discarded_id` identifies an early image superseded by a newer
  result. Check the frame outcome to distinguish a repeat from a fresh send.

### Trace the polls after an early submission (experimental, Windows build 38)

This option records callback, poll and frame times around the regular poll
that follows an early WGC submission.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --early-window-trace --gpu-trace fence --frame-trace
python windows/analyze_early.py run.early.tsv
```

It is off by default and never saved. Set Target FPS to 60 and enable app
capture. Keep the three trace options together in the order shown above.
The send buffer setting is optional. The extra local `.early.tsv` file
holds up to 256 submissions or 1 MiB.
Existing logs, capture decisions and the wire format stay the same. Exit the
sender normally before reading the files.
See [format, analysis and limits](docs/early-window-trace.md).

### Allow a follow-up early submission (experimental, Windows build 39)

After a first early submission was sent and the regular poll of that tick
found no frame, this option allows one more early submission before the next tick.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit --wgc-early-followup --gpu-trace fence --frame-trace
python windows/compare_followup.py --off A.frames.tsv --on B.frames.tsv
```

It is off by default and never saved. Set Target FPS to 60 and enable app
capture. Keep the option directly after `--wgc-early-submit`. It cannot be
combined with `--early-window-trace`. A follow-up never leads to another one
and needs the same 12 ms. The additional GPU job can compete with the game.
Without the option, submissions and trace formats stay the same.
See [conditions, trace columns and comparison](docs/early-followup.md).

### Trace WGC notifications (experimental, Windows build 29)

Compare the GPU baseline above with a separate run using this command.

```powershell
./FrameRelay.exe --profile --send-buffer-mib 256 --retry-readback --wgc-trace --gpu-trace baseline --frame-trace
```

Use `--wgc-trace` once, immediately before `--gpu-trace baseline` on a live
profile command. It is off by default and never saved. It cannot be combined
with a probe or GPU fences. The extra local `.wgc.tsv` file (64 MiB maximum)
records WGC callback and collection timing. Existing log formats stay the same.
A notification does not identify a particular frame. Exit the sender normally
and check the footer for loss or truncation before comparing runs.
See [WGC trace format and analysis](docs/wgc-trace.md).

### Mac receiver diagnostics (plugin build 18 and later)

1. While the source is receiving, open its properties and click **Start receiver diagnostics (5 min)**. This is a local action. It does not start a speed test, change Windows settings or interrupt media. Finish any pending edits first.
2. Check **Recording**, then close the properties window to avoid the extra preview. Open it again to **Stop receiver diagnostics**, or let the five-minute timer expire. The button takes effect immediately, even if you later cancel the dialog. The choice is never saved in a scene.
3. After **Saved**, use the newest `receiver-*.packets.tsv` in `~/Library/Logs/FrameRelay/`. **Lost** counts missing diagnostic records. **Failed to save** means the trace is unreliable. The receiver continues on a full queue or file error. No trace is written by default. Source destruction waits for the final disk flush.
4. For matching, start Windows build 18 or later with `--profile` before the Mac trace and exit the sender normally after the trace. Keep the Windows summary CSV to distinguish synthetic trials. An older sender can still stream. It cannot provide the matching packet file.

The file contains numeric packet metadata including original sender timestamps and local timing, without addresses, names or media. Keep these logs private. The next header read after starting arms the first row. A packet already being read can be absent at either edge. Only complete media bodies count. Each connection, changed settings revision or capture mode, blocked interval and speed-test restart separates media segments. Control packets and speed-test bytes do not enter the media totals.

- `start_ns` marks entry into the local header reader. The first successful header call ends at `header_first_end_ns`. Header end, body start/end and OBS entry are local monotonic times. Header/body durations include the time between calls. The corresponding `*_recv_ns` and `*_max_ns` measure total and longest time inside recv, including data waits, copying and descheduling. Calls and short successful reads exclude interrupted calls.
- `read_gap_ns` runs from body completion to entry into the very next header read, even if that header carries control data. In Inline mode it includes lock wait and hold times, packed conversion, synchronous OBS output and `post_obs_ns` after that output. In Split mode the next read can start before OBS returns, in which case `post_obs_ns` is blank. These durations overlap. Buffer growth before reading the body is separate. OBS return does not confirm display or recording. Blank means unknown or unsampled. A skipped conversion or resize takes zero time.
- Approximately once a second the receiver samples `SO_RCVBUF` and unread bytes after a body. Neither is the live advertised TCP window. These queries and the file writer are disabled during normal use.
- Run `python3 mac/pair_traces.py WINDOWS.packets.tsv MAC.packets.tsv` for a JSON summary. It checks consecutive unique header keys and consistent relative byte and packet counts. It skips ambiguous matches and breaks at lost records. Inspect warnings, span coverage and the preceding packets before interpreting long writes. Local clocks are independent. Timing associations cannot establish causality or one-way latency.

Build 19 appends columns to the receiver TSV. Use the current matching script
for all receiver formats. In Split mode (`split=1`), `queue_wait_ns` measures body
completion to delivery processing, including waits to enqueue. `queue_depth`
counts queued packets at submission, including the new one.
`backpressure_ns` counts time waiting for a free slot or queue space.
`delivered` describes completion of the OBS call, separate from trace loss.
A delivery still in progress at the end of a trace may be outside the file.
`body_max_*` identifies the longest body recv attempt, offset, request and return
size. The first body call is sampled about once per second for elapsed time,
thread CPU time and unread bytes before and after. This sample can differ
from the longest call. CPU time alone cannot distinguish socket waits from
scheduling delays.

Build 20 adds five fields for video in both modes. During diagnostics,
`body_cpu_ns` measures receiver-thread CPU across the entire body read,
including loop and probe costs. Before reading each video body, the receiver
randomly selects about one in eight for detailed sampling (`body_detail=1`).
For these, `body_max_cpu_ns`, `body_max_unread_before_bytes` and
`body_max_unread_after_bytes` refer to the same attempt as `body_max_call`
(first maximum, including interrupted attempts). The CPU clock brackets the
elapsed-time measurements. Socket readings are snapshots taken just outside
that interval. Other videos (`body_detail=0`) only get the post-call reading
when the longest attempt takes at least 4 ms. Audio leaves all five blank.
An unavailable reading stays blank. Zero is a measured value.

For a comparison, trace Inline and then Split with the same sender, scene and
settings. Inspect `receiver.video_sampling` in the paired JSON for counts by
mode and selection. A complete sample has a numbered longest call, duration,
return value, CPU and both socket readings. Slow bodies have over 1/60 s
summed inside recv. Check sample counts before comparing tails. Detailed
probes can change timing, so compare sampled and unsampled body duration,
CPU and read calls. Next write and receive-window timings refer to the next
paired packet, including audio. Sequence gaps count skipped ticks up to the
next video within the same matched run. Earlier builds have unknown selection.
These data cannot by themselves identify why a thread waited or establish
the effect of buffer size.

Build 22 appends a random per-activation `trace_session`, the local
`receiver_pid` and `receiver_tid`, and the exact `body_max_start_ns` and
`body_max_end_ns` of each video's longest call. These last two use the
existing monotonic clock samples even outside the detailed CPU sample.
The thread is the network reader in both modes. Keep these identifiers private.

Build 23 adds `qos_requested` (0 or 1) and `qos_state` for the packet body.
States are 0 normal, 1 verified request, 2 already high, 3 baseline unavailable,
4 request rejected, 5 request unverified and 6 recovery after a failed restore.
The scheduling comparison excludes mixed or unsuccessful requests. Older
traces report unknown QoS. A new Split connection can change the reader ID.

For an offline comparison run
`python3 -B mac/receiver_schedule.py WINDOWS.packets.tsv MAC.packets.tsv --fps 60`
using the actual target rate. Optionally select an inclusive sender packet range
with `--window STREAM FIRST LAST`. Use one fixed resolution and capture setting
per comparison. Check the sender profile for changes. Each matched run compares
videos before sequence gaps to videos before continuous sequences. Separately,
the report finds whole skipped tick intervals inside Windows writes, including
audio, and compares video packets immediately preceding those writes to other
video predecessors. Those groups can differ. Only gaps between paired videos
are observable. Each write uses its start plus the sum of header and body
durations, a lower bound that excludes time between calls. Unconfirmed ticks
may still overlap a write. If any write timing is missing, the unconfirmed
count is null and write groups cover only known rows. Serial packet intervals
that overlap on the same host invalidate a run.
Check coverage, exclusions and warnings before interpreting
the counts. Body time includes the longest call. Never add the two durations.

No system trace is started. Without external evidence, scheduling is unknown.
For an independently verified trace only, `--states FILE.tsv` accepts these
tab-separated numeric columns in order (header required).

```text
trace_session	receiver_pid	receiver_tid	stream	start_ns	end_ns	state	error_ns	lost
```

This is an interchange format, not a raw Instruments file. Before conversion
verify process and thread lifetimes, session and connection, clock anchors
and drift. Use half-open intervals in the receiver monotonic clock. Mark
unverified spans as unknown (0), running as 1, runnable as 2 and blocked as 3.
Provide a conservative clock error bound in nanoseconds and a lost-event count.
Mark gaps or unknown error bounds with state 0. Withhold the file if identity
or clock conversion cannot be verified. Coverage gaps, lost events and clock
errors over 1 ms invalidate the affected interval. Overlaps reject the file.
A blocked thread alone does not identify a network delay.

For local testing, set `FR_DEFAULTS=1` to exercise the build 28 defaults
on the first connection. Without it the harness selects Inline or, with
`FR_SPLIT=1`, a specific Split variant using `FR_QOS=1` and/or
`FR_LARGE_BUFFERS=1`. Set `FR_TRACE=1` before the loopback command. Use `FR_TRACE_FAIL=1` with it for a storage failure, or omit both variables for the same stream without tracing. The script isolates diagnostic files in a temporary home inside the test output folder and leaves them there for inspection. With `FR_CONTROL=1`, the simulated peer identifies as build 18 by default, or build 17 with `FR_BUILD17=1`.

### Windows WGC and TCP diagnostics (build 18 and later)

Normal launches and `--profile` request an 8 ms minimum update interval
for WGC with two buffers. An unavailable or rejected setting uses a new
session at the system interval. A normal launch creates no diagnostic file.

Use one command per launch. Exit the previous sender first. Keep target FPS,
format, scene and receiver settings fixed. Check that the active mode is WGC.

| Command | One-process setting | Expected CSV trial / status / pool |
|---|---|---|
| `./FrameRelay.exe --profile` | Request 8 ms, two buffers | 1 / 2 / 2 |
| `./FrameRelay.exe --profile --wgc-default` | System interval, two buffers | 0 / 1 / 2 |
| `./FrameRelay.exe --profile --wgc-8ms` | Request an 8 ms minimum update interval | 1 / 2 / 2 |
| `./FrameRelay.exe --profile --wgc-12ms` | Live video, request 12 ms with two buffers | 3 / 2 / 2 |
| `./FrameRelay.exe --profile --wgc-pool3` | System interval, three buffers | 2 / 2 / 3 |
| `./FrameRelay.exe --profile --probe-none` | Synthetic grey, no screen capture | blank |
| `./FrameRelay.exe --profile --probe-wgc` | Synthetic grey, receive and release WGC frames | 1 / 2 / 2 |

**Both probes send live audio and replace the picture with uniform grey.**
Enable fullscreen app capture and keep a qualifying app in the foreground.
The sender waits without a target. Neither probe transmits captured pixels.
The Mac capture indicator may show waiting. Check the sender status and
CSV mode (`probe_none` or `probe_wgc`). The latter requires a first frame,
then drains the pool without copying or converting its textures. Verify
continued frame arrivals. Compare the probes at identical output settings
to measure the combined effect of the session and draining. Exit and restart
without probe options to restore live pictures. `synthetic_sent` is separate
from fresh and repeated real frames.

With profiling enabled a separate `.packets.tsv` file shares the summary
CSV's basename. Allow roughly 5 MB per 3 minutes at 60 fps with audio.
Exit normally to flush it. Each row describes one completed media write.
The final `#end` line gives the number of records lost since the last row.
A missing footer means the trace is incomplete. Storage errors can disable
tracing without interrupting media. A full queue drops records, counted in
`lost_before` on the next row (across streams).

* Each new capture loop starts a new `stream`. The first media write has
  `ordinal` 1. `media_end` counts all completed media bytes including the
  48-byte headers in that stream, even across trace losses. It excludes
  control, status and speed-test traffic. It is not an acknowledgement.
* Match the existing header fields `kind` (1 video, 2 audio, 4 packed),
  `sequence`, `timestamp` and `body_bytes` as integers. Video and audio
  sequences are independent. Use consecutive matches and check resets.
  Look at preceding writes too. Never subtract clocks from different hosts.
* `start_ns` is the local monotonic time just after the first TCP snapshot.
  Header and body times include all successful calls for that part.
  `pair_version` is blank for invalid pairs. Only v1 has limitation deltas.
  Window and in-flight snapshots are bytes. `sndbuf_bytes` is sampled once
  at stream start and does not measure live backlog or effective capacity.
  Empty fields mean unknown. No payload is recorded.

The appended `tcp_audio_*` and `tcp_video_*` fields describe completed
media writes in each row. Header and body times are totals and maxima in ns.
Partial writes count short successful send calls. `query_ns` measures the
TCP snapshots surrounding each packet. Existing send phase times include
these queries. Each pair contributes to one of v1, v0 or unknown (including
missing samples and counter resets). RTT is the maximum observed after a
valid pair. Retransmitted bytes and timeouts are deltas during sampled writes.
Only v1 exposes cumulative receiver-window, congestion-window and sender
limitation time deltas in ms. A blank means unavailable. The worst fields
describe the longest header plus body write of that media type, including
its payload size and paired deltas. A zero delta can reflect timer resolution.
These samples cannot identify a specific receiver function or account for
activity between writes. A failed final packet may have no completed row.
See [Windows TCP_INFO_v1](https://learn.microsoft.com/en-us/windows/win32/api/mstcpip/ns-mstcpip-tcp_info_v1).

Use the exact options and order above. You may append the send buffer option
(build 24), one readback option for live capture (immediate or delayed) and a
final `--frame-trace` (build 26). For live capture, build 28 also accepts
`--gpu-trace baseline` or `--gpu-trace fence` immediately before `--frame-trace`.
Build 29 allows `--wgc-trace` directly before `--gpu-trace baseline` for live
capture. The 4 ms readback mode excludes the WGC notification trace and, before
build 32, the fence trace. Build 38 allows `--early-window-trace` directly
before `--gpu-trace fence` together with `--wgc-early-submit`. Build 39 allows
`--wgc-early-followup` directly after `--wgc-early-submit`, but not together
with `--early-window-trace`.
Other combinations and unrecognized arguments exit with code 87
to avoid starting live capture on a typo.
To inspect an invalid invocation in PowerShell, check the ExitCode of the
process returned by `Start-Process -Wait -PassThru`.
The options never persist or change the send rate. The third buffer uses
additional GPU memory. Shorter intervals may increase capture and GPU work.
Use a recent Windows SDK (26100 or later) for the interval trial.

The original CSV columns retain their positions. Additional WGC columns are
blank outside WGC. `wgc_trial` identifies the request. `wgc_status` is 1 for
control, 2 for applied, 3 for unsupported, 4 for a readback mismatch, and 5 for
other trial failure. With 3–5 a fresh default session is attempted once.
Exclude these rows from trial comparisons. Check `wgc_pool` and
`wgc_min_100ns` (interval readback in 100 ns units, blank if unknown,
80000 for 8 ms or 120000 for 12 ms). Readback does not guarantee a frame rate.

`wgc_cb_*` counts time between callbacks in millisecond ranges with inclusive
lower bounds at 0, 5, 10, 15, 17 and 20. Check `wgc_notification_polls` for
coverage. `wgc_held_*` measures dequeue to selection of the chosen candidate.
`wgc_future_*` measures how far selected timestamps lead the sample clock.
Those frames still contribute to `wgc_timestamp_missing`, along with
`wgc_stamp_nonpositive`, `wgc_clock_error` and `wgc_stamp_error`.
Timing fields use count, mean and maximum in nanoseconds.

- Rows cover approximately one second, split by actual output mode and stream.
  A reconnect, speed test or settings restart starts a new stream. Times are
  relative to that stream. A gap in the row index indicates discarded telemetry.
  Transitions and the last row may be short. Each row holds at most one
  contiguous missed range, so a second gap starts another row. Only completed
  iterations contribute. `dropped_rows` reports discarded telemetry since
  the last successful enqueue when a subsequent row is available.
- `ticks` counts processed video slots and `missed_ticks` counts skipped scheduling
  slots. Waiting and blocked slots have no sent frame. `fresh_sent` counts a new
  readback and `repeat_sent` counts reuse of the last buffer. Neither compares
  pixel content. These are sender counts, independent of OBS reception.
- CPU timings are elapsed nanoseconds. Each stage reports count, mean and peak.
  Missing samples have count zero and blank times. Timer waits are intentional,
  lateness is relative to the next scheduled slot. Audio includes its socket writes.
  Video poll includes acquisition, submission, nonblocking map attempts and CPU
  copy. Do not sum nested timings. Video send includes socket backpressure and
  does not measure receiver delivery or CPU utilization.
- Build 14 appends columns to the build 13 schema. `wgc_notifications` counts
  signals. A zero `wgc_notification_polls` means no notification coverage.
  `wgc_dequeued` includes superseded candidates. `wgc_early_hits` counts early
  drains that obtained a candidate. An empty drain can still leave an earlier
  candidate ready. `wgc_empty_ticks` counts ticks without a candidate across
  both checks. `wgc_empty_run_max` includes consecutive empty ticks carried
  across rows. Age and interval use the selected WGC frame timestamp.
- `last_collected_id` and `last_sent_id` track selected copies through GPU
  readback and successful socket writes. They restart for each capture device.
  `repeat_pending` counts repeats with outstanding GPU or submission work.
  `repeat_idle` counts the rest. These observations do not establish cause.
- `audio_read` includes device reads, copies and release. `audio_send` and
  `video_send` include both header and payload. `wake_late` measures overshoot.
  For each skipped slot the sender examines its whole scheduled interval,
  including intervening audio service and the previous tick. `miss_first`
  through `miss_last` are inclusive. `miss_late_ns` is elapsed time since the
  first missed slot was due. The nine `miss_*` phase counts in build 27 sum to
  `missed_ticks`. In `miss_trace` each run is phase number and length, e.g.
  `4:2|7:1` for two slots spent in audio send followed by a mixed slot. Codes in
  order are 1 control/checks, 2 video processing, 3 audio read, 4 audio send,
  5 video send, 6 wake overshoot, 7 multiple measured stages, 8 unknown,
  9 readback timer wait (`miss_retry_wait`, added in build 27).
  Runs beyond the first 16 still contribute to the counts. Their slot count
  appears in `miss_trace_omitted`. Unmeasured gaps are never assigned to
  the next socket write.
- GPU timestamps sample one in six source copies. The three intervals cover the
  source copy, conversion and packing dispatch, and staging copy. They are counted
  in the row where results become available. They exclude the OS capture
  producer. Invalid or skipped samples are counted and pending results can be
  lost on teardown. A busy map can be normal while an older slot is available.
  Discarded slots are older readbacks superseded by a newer completed image.
- Compare normal and profiled runs using the same scene. Use a separate game
  frame trace for FPS and display timing. Sender measurements alone cannot
  attribute game frame loss or establish end-to-end latency.
