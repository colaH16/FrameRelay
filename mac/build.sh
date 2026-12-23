#!/bin/bash
set -euo pipefail
test_flags=()
if [[ $# == 5 && "$5" == --test-fallback ]]; then
    test_flags=(-DFR_TEST_FALLBACK)
elif [[ $# != 4 ]]; then
    echo "Usage: $0 <obs-studio source> <SIMDe include root> <OBS.app> <output directory>" >&2
    exit 2
fi
src="$(cd "$(dirname "$0")" && pwd)"
obs="$1/libobs"
frameworks="$3/Contents/Frameworks"
bundle="$4/FrameRelay.plugin"
contents="$bundle/Contents"
mkdir -p "$contents/MacOS" "$contents/Resources" "$4/include"
# OBS generates this header for installation paths. No install paths are used here.
printf '#pragma once\n' > "$4/include/obsconfig.h"
# Bake the loaded bundle identity into the binary, even if a newer bundle
# replaces it on disk while OBS is open.
version=$(plutil -extract CFBundleShortVersionString raw "$src/Info.plist")
build=$(plutil -extract CFBundleVersion raw "$src/Info.plist")
[[ "$version" =~ ^[0-9]+([.][0-9]+)*$ && "$build" =~ ^[0-9]+$ ]] || exit 3
xcrun clang++ -arch arm64 -std=c++20 -O3 -fvisibility=hidden -Wall -Wextra \
    -isystem "$obs" -isystem "$2" -I "$4/include" \
    -DFR_VERSION=\"$version\" -DFR_BUILD=\"$build\" \
    ${test_flags[@]+"${test_flags[@]}"} -bundle "$src/receiver.cpp" -F "$frameworks" -framework libobs \
    -Wl,-rpath,@executable_path/../Frameworks -o "$contents/MacOS/FrameRelay"
cp "$src/Info.plist" "$contents/Info.plist"
plutil -lint "$contents/Info.plist"
codesign --force --sign - "$bundle"
codesign --verify --strict "$bundle"
