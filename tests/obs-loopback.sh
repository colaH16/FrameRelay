#!/bin/bash
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
# AC-047/051. Every run first checks the default Split, raised priority and
# large buffers on the first connection. The source buttons then select the
# receiver for the media and control checks:
#   (none)                    Inline
#   FR_SPLIT=1                Split with normal priority and buffers
#   FR_QOS=1                  Keep raised priority (with FR_SPLIT=1)
#   FR_LARGE_BUFFERS=1        Keep large buffers (with FR_SPLIT=1)
#   FR_DEFAULTS=1             Keep all three without clicking anything
# FR_CONTROL=1 uses protocol 7 and tests both cursor switches. With it,
# FR_BUILD18=1 or FR_BUILD17=1 selects protocol 6, FR_BUILD9=1 or FR_BUILD7=1
# selects protocol 5. Without FR_CONTROL, FR_LEGACY=1 selects 3 instead of 4.
# FR_RECONNECT=1 FR_CONTROL=1 uses protocol 8 instead (AC-174..177). It repeats
# the control checks, then tests both reconnect buttons, input audio changes,
# failures, late answers, drafts and a second source. It waits out two
# eight-second deadlines. Every other run expects both buttons to be disabled.
# FR_PORTS=1 FR_CONTROL=1 also tests offline storage, concurrent sources and
# live changes on loopback TCP ports 42110, 42111 and 52110 before media.
# FR_TEST_FALLBACK=1 builds the plugin with the simulated faults and
# FR_LARGE_REDUCED=1, which caps the receive buffer request at 4 MiB.
if [[ ${FR_TEST_FALLBACK:-} == 1 ]]; then
    "$src/../mac/build.sh" "$@" --test-fallback
else
    "$src/../mac/build.sh" "$@"
fi
f="$3/Contents/Frameworks"
bundle="$4/FrameRelay.plugin/Contents"
xcrun clang++ -std=c++20 -O2 -arch arm64 -isystem "$1/libobs" -isystem "$2" -I "$4/include" \
    -F "$f" -framework libobs -Wl,-rpath,"$f" "$src/obs-loopback.cpp" -o "$4/obs-loopback"
export FR_EXPECT_VERSION="macOS OBS Plugin $(plutil -extract CFBundleShortVersionString raw "$bundle/Info.plist") · Build $(plutil -extract CFBundleVersion raw "$bundle/Info.plist")"
# Keep both positive and negative file checks away from the user's logs.
test_home="$(mktemp -d "$(cd "$4" && pwd -P)/loopback-home.XXXXXXXX")"
mkdir -p "$test_home/Library/Logs"
if [[ ${FR_TRACE:-} == 1 && ${FR_TRACE_FAIL:-} == 1 ]]; then
    # A regular file prevents creating the log directory even when running as root.
    : > "$test_home/Library/Logs/FrameRelay"
fi
export HOME="$test_home" FR_LOOPBACK_HOME="$test_home"
"$4/obs-loopback" "$bundle/MacOS/FrameRelay" "$bundle/Resources" "$f/libobs-opengl.dylib"
