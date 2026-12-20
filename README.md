# FrameRelay

A Beam-based alternative to NDI Screen Capture for streaming HDR video and 7.1 surround audio from Windows to OBS on macOS.

**Experimental build.** This project pairs a Windows tray application with an Apple Silicon OBS input source. The Windows sender captures the primary desktop and the default playback device. It does not require OBS on Windows. The pair uses a dedicated TCP protocol and cannot connect to stock NDI or Beam receivers.

## Before you start

Use only a trusted, isolated LAN. The stream includes the whole primary desktop and system playback audio. It is unencrypted. Address filtering and the protocol greeting do not authenticate devices. Do not forward TCP port 52110 to the internet. If a firewall rule is needed, limit inbound access to the sender app, dedicated interface and receiver address.

- Windows x64 with a non-rotated HDR primary display, FP16 DXGI desktop duplication and a Direct3D 11 GPU. The default Windows playback endpoint must expose a 48 kHz 7.1 float mix (FL, FR, FC, LFE, BL, BR, SL, SR). A virtual surround headphone mix that exposes only stereo is insufficient.
- An Apple Silicon Mac with OBS Studio 33. Use 7.1 channels and P010, Rec. 2100 (PQ), Limited. Match the OBS canvas and frame rate to the incoming signal to avoid scaling or frame conversion.
- An isolated wired LAN with manually configured private IPv4 addresses on the same subnet. Use the same pair at each end.

## Try a build

1. In **Actions → Windows sender**, download a successful run's Windows x64 artifact. Extract the EXE and launch it. Set **This Windows PC** and **Allowed Mac**, then click **Save and listen**. The tray icon opens settings and status. To start at sign-in, place the EXE or its shortcut in the folder opened by `shell:startup`. Settings are saved for the current Windows account.
2. With OBS closed, place the locally built `FrameRelay.plugin` in `~/Library/Application Support/obs-studio/plugins/`. Test bundles are ad-hoc signed and not notarized. Use a local build if macOS blocks a downloaded bundle.
3. In OBS, add a **FrameRelay** source. Fill in the local Mac and Windows sender addresses. Put the source on the active program scene. A hidden source or a properties preview alone should not start capture. Check source properties for errors. If HDR or 7.1 is unavailable, correct the indicated setting.
4. Play known HDR material and an eight-channel test signal. Verify the channel meters and a short local recording. Hiding the source should release desktop capture on Windows. DXGI may omit the hardware mouse pointer. The sender transmits static desktops at the stream cadence by repeating the most recent image.

To stop, choose **Exit** from the tray. To remove, delete the startup item and EXE, remove the source and quit OBS before removing the plugin. The Windows settings live in `HKCU\\Software\\FrameRelay`.

## Build and test

Windows uses MSVC, CMake and the Windows SDK. From a Visual Studio developer shell run

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The test runner compiles the embedded compute shader without opening a display and checks audio layout and packet validation. Live capture, device changes and game performance need Windows hardware.

For macOS use Xcode command line tools, a matching OBS source tree (tested with 33.1.0-beta1), SIMDe headers (tested with 0.8.2) and an installed OBS.app. Run from this repository with the paths adjusted to your system.

```sh
mac/build.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
tests/obs-loopback.sh "$OBS_SOURCE" "$SIMDE_ROOT" "$OBS_APP" "$TMPDIR/FrameRelay"
```

The loopback test uses TCP 52110 on localhost, creates its own libobs context and checks PQ levels, independent channels and disconnect. It does not install a source into an existing OBS configuration. The reported unique-frame count distinguishes repeated pixels from actual frame updates.

## Credits

The raw video plane layout and asynchronous delivery design are adapted from [YorVeX/xObsBeam](https://github.com/YorVeX/xObsBeam). See [the upstream MIT notice](LICENSE-Beam). FrameRelay uses its own sender, stream headers and native receiver. It is an independent project.
