#!/bin/bash
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
# AC-047/051. Run the same media and control checks in A by default.
# FR_SPLIT=1 selects B through the source button after the first connection.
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
