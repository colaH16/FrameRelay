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
qt="${FR_QT_ROOT:?Set FR_QT_ROOT to the Qt SDK matching OBS}"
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
    -isystem "$obs" -isystem "$1/frontend/api" -isystem "$2" -I "$4/include" \
    -DFR_VERSION=\"$version\" -DFR_BUILD=\"$build\" \
    ${test_flags[@]+"${test_flags[@]}"} -bundle "$src/receiver.cpp" "$src/monitor.cpp" \
    -F "$qt/lib" -framework QtWidgets -framework QtGui -framework QtCore \
    -F "$frameworks" -framework libobs -framework CoreFoundation "$frameworks/obs-frontend-api.dylib" \
    -Wl,-rpath,@executable_path/../Frameworks -o "$contents/MacOS/FrameRelay"
cp "$src/Info.plist" "$contents/Info.plist"
plutil -lint "$contents/Info.plist"
codesign --force --sign - "$bundle"
codesign --verify --strict "$bundle"
# Homebrew keeps this background-only bundle in staging. A bundle allows
# the release to staple its own notarization ticket for offline validation.
guard="$4/FrameRelayUpgrade.app"
mkdir -p "$guard/Contents/MacOS"
cat > "$guard/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>org.framerelay.obs.upgrade</string>
    <key>CFBundleName</key><string>FrameRelayUpgrade</string>
    <key>CFBundleExecutable</key><string>FrameRelayUpgrade</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$version</string>
    <key>CFBundleVersion</key><string>$build</string>
    <key>LSBackgroundOnly</key><true/>
</dict></plist>
EOF
xcrun clang++ -arch arm64 -std=c++20 -O2 -fobjc-arc -Wall -Wextra \
    "$src/upgrade.mm" -framework AppKit -o "$guard/Contents/MacOS/FrameRelayUpgrade"
codesign --force --sign - "$guard"
codesign --verify --strict "$guard"
