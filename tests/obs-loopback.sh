#!/bin/bash
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
"$src/../mac/build.sh" "$@"
f="$3/Contents/Frameworks"
bundle="$4/FrameRelay.plugin/Contents"
xcrun clang++ -std=c++20 -O2 -arch arm64 -isystem "$1/libobs" -isystem "$2" -I "$4/include" \
    -F "$f" -framework libobs -Wl,-rpath,"$f" "$src/obs-loopback.cpp" -o "$4/obs-loopback"
export FR_EXPECT_VERSION="macOS OBS Plugin $(plutil -extract CFBundleShortVersionString raw "$bundle/Info.plist") · Build $(plutil -extract CFBundleVersion raw "$bundle/Info.plist")"
"$4/obs-loopback" "$bundle/MacOS/FrameRelay" "$bundle/Resources" "$f/libobs-opengl.dylib"
