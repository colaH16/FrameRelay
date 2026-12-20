# FrameRelay

A Beam-based alternative to NDI Screen Capture for streaming HDR video and 7.1 surround audio from Windows to OBS on macOS.

**Experimental build.** This project pairs a Windows tray application with an Apple Silicon OBS input source. The Windows sender captures the primary desktop and the default playback device. It does not require OBS on Windows. The pair uses a dedicated TCP protocol and cannot connect to stock NDI or Beam receivers.

## Before you start

Use only a trusted, isolated LAN. The stream includes the whole primary desktop and system playback audio. It is unencrypted. Address filtering and the protocol greeting do not authenticate devices. Do not forward TCP port 52110 to the internet. If a firewall rule is needed, limit inbound access to the sender app, dedicated interface and receiver address.

- Windows x64 with a non-rotated HDR10 or SDR primary display, DXGI desktop duplication and a Direct3D 11 GPU. The default playback endpoint can expose a 48 kHz float mix in stereo, 5.1 or 7.1 surround. A virtual device exposing only stereo sends two channels. If audio is missing, unsupported or lost, video continues. After changing audio devices, hide and show the source to reconnect.
- An Apple Silicon Mac with OBS Studio 33. For HDR recording use P010, Rec. 2100 (PQ), Limited. For SDR use Rec. 709. Match audio channels to the Windows mix. Match the OBS canvas and frame rate to the incoming signal to avoid scaling or frame conversion.
- An isolated wired LAN with manually configured private IPv4 addresses on the same subnet. Use the same pair at each end.

## Try a build

1. In **Actions → Windows sender**, download a successful run's Windows x64 artifact. Extract the EXE and launch it. Set **This Windows PC**, **Allowed Mac**, **Media limit (Mbps)** and **Target FPS**, then click **Save and listen**. The tray icon opens settings and status. To start at sign-in, place the EXE or its shortcut in the folder opened by `shell:startup`. Settings are saved for the current Windows account.
2. With OBS closed, place the locally built `FrameRelay.plugin` in `~/Library/Application Support/obs-studio/plugins/`. Test bundles are ad-hoc signed and not notarized. Use a local build if macOS blocks a downloaded bundle.
3. In OBS, add a **FrameRelay** source. Fill in the local Mac and Windows sender addresses. Put the source on the active program scene. A hidden source or a properties preview alone should not start capture. Check source properties for errors. The source reports incoming color and audio independently. Differences from OBS output settings trigger a warning without blocking the connection. OBS may convert color or remix audio. FrameRelay never changes your OBS settings.
4. Play known material and a channel identification signal for the selected speaker layout. Verify the channel meters and a short local recording. Hiding the source should release desktop capture on Windows. DXGI may omit the hardware mouse pointer. The sender transmits static desktops at the stream cadence by repeating the most recent image.

To stop, choose **Exit** from the tray. To remove, delete the startup item and EXE, remove the source and quit OBS before removing the plugin. The Windows settings live in `HKCU\\Software\\FrameRelay`.

## Identify the running sender

Left-click the Windows tray icon to see the running version, build and wire protocol. The tooltip and right-click menu also show the build. Local builds use the label `local`. Exit a running copy before starting an updated EXE. Only one sender can run per login session.

Opening the window reads the primary display mode and the default playback mix once, even while waiting for OBS. This does not start capture. The **Transmission** section reports the active mode or a reason the sender is waiting. Display refresh rate (Hz) and target send rate (FPS) are separate. A device read failure leaves the sender and settings available. Click the tray icon again to refresh.

The FrameRelay source properties in OBS show the version and build of the loaded Mac plugin, including while disconnected or running a speed test. Restart OBS after replacing a plugin. Build 4 keeps protocol 3 and works with build 3 on the other computer.

## Stream settings and speed test

Use matching sender and receiver builds (protocol version 3, starting with build 3). Windows keeps the primary display resolution and never changes its refresh rate. Choose 1–240 FPS and 1–100000 Mbps. The defaults are 60 FPS and 8000 Mbps. When a session starts, the sender tries 10-bit 4:2:2 (v210), then tightly packed 10-bit 4:2:0. If neither fits, the app reports the reason and stops media. The connection remains available for a speed test.

| Native resolution at 60 FPS | v210 video | Packed 4:2:0 video | Default selection |
| --- | ---: | ---: | --- |
| 3440 × 1440 | 6.35 Gbps | 4.46 Gbps | 4:2:2 |
| 3840 × 2160 | 10.62 Gbps | 7.46 Gbps | 4:2:0 |

The sender reserves room for a boundary frame, audio and headers. It checks media bytes against a rolling one-second budget before sending each packet. Leave room for TCP and link overhead. Each video packet must fit within 64 MiB. Both paths use a compute shader without a video codec. The Mac expands packed 16 × 2 tiles to P010 for OBS. A target FPS does not guarantee that many distinct frames.

**Run the speed test outside recordings.** Open the active source properties and click **Start 180-second speed test**. Audio and video stop while the sender transmits uncapped test data on the same connection. The Mac shows the overall average, slowest second and lowest ten-second moving average (one-second steps). **Cancel speed test** ends the test early and marks it incomplete. On completion or cancellation, the source reconnects with the previous settings. No bandwidth setting is changed.

## Build and test

Windows uses MSVC, CMake and the Windows SDK. From a Visual Studio developer shell run

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The test runner compiles the four embedded HDR/SDR and chroma shader variants without opening a display and checks audio layout and packet validation. Live capture, device changes and game performance need Windows hardware.

For macOS use Xcode command line tools, a matching OBS source tree (tested with 33.1.0-beta1), SIMDe headers (tested with 0.8.2) and an installed OBS.app. Run from this repository with the paths adjusted to your system.

```sh
mac/build.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
tests/obs-loopback.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
```

The loopback test uses TCP 52110 on localhost, creates its own libobs context and checks PQ or SDR levels, independent channels and disconnect. It does not install a source into an existing OBS configuration. The reported unique-frame count distinguishes repeated pixels from actual frame updates.

Set `FR_PACKED=1` before the loopback command to test packed 4:2:0. Add `FR_SPEED=1` for a 180-second throttled synthetic stream, or `FR_CANCEL=1` to exercise cancellation and reconnection. These runs do not measure LAN capacity.

For the video and audio matrix, run the loopback script with `FR_CHANNELS=2`, `6`, `8` or `0` (no audio), with and without `FR_SDR=1`. Use `FR_OBS71=1 FR_CHANNELS=2` for stereo into a 7.1 profile. Use `FR_MISMATCH=1` for HDR and 7.1 into SDR stereo. The latter checks continued output and a warning, without asserting a particular tone map or downmix.

## Credits

The raw video plane layout and asynchronous delivery design are adapted from [YorVeX/xObsBeam](https://github.com/YorVeX/xObsBeam). See [the upstream MIT notice](LICENSE-Beam). FrameRelay uses its own sender, stream headers and native receiver. It is an independent project.
