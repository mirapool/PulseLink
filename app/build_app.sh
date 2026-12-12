#!/bin/sh
# Builds PulseLink.app around an existing clocklink binary.
#
#   app/build_app.sh [BUILD_DIR]      (default: build)
#
# Run `cmake --build BUILD_DIR` first; BUILD_DIR/clocklink is copied into the
# app. The Swift launcher is built for the same architectures as clocklink, so
# configuring CMake with -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" gives a
# universal app.
set -eu
cd "$(dirname "$0")/.."

BUILD_DIR=${1:-build}
BIN="$BUILD_DIR/clocklink"
APP="$BUILD_DIR/PulseLink.app"
VERSION=${PULSELINK_VERSION:-$(git describe --tags --always 2>/dev/null || echo dev)}
[ -x "$BIN" ] || { echo "missing $BIN - run: cmake --build $BUILD_DIR" >&2; exit 1; }

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"

ARCHS=$(lipo -archs "$BIN")
SLICES=""
for a in $ARCHS; do
  out="$BUILD_DIR/PulseLink-$a"
  xcrun swiftc -O -target "$a-apple-macos11" -o "$out" app/PulseLinkApp.swift
  SLICES="$SLICES $out"
done
# shellcheck disable=SC2086
lipo -create $SLICES -output "$APP/Contents/MacOS/PulseLink"
# shellcheck disable=SC2086
rm -f $SLICES
cp "$BIN" "$APP/Contents/MacOS/clocklink"

cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>PulseLink</string>
  <key>CFBundleDisplayName</key><string>PulseLink</string>
  <key>CFBundleIdentifier</key><string>local.pulselink.app</string>
  <key>CFBundleExecutable</key><string>PulseLink</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>CFBundleShortVersionString</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>11.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSHumanReadableCopyright</key><string>GPL-2.0-or-later. Uses Ableton Link (GPLv2).</string>
  <key>NSLocalNetworkUsageDescription</key>
  <string>PulseLink uses Ableton Link on the local network to share the MIDI clock's tempo, beat and start/stop with other apps and devices.</string>
</dict>
</plist>
PLIST

# Ad-hoc signature (required to run on Apple silicon); inner binary first.
codesign --force -s - "$APP/Contents/MacOS/clocklink"
codesign --force -s - "$APP"
echo "built $APP ($ARCHS, version $VERSION)"
