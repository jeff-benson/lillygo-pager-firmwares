#!/bin/sh
# Builds "AtomS3 Sniffer.app" (universal arm64 + x86_64, ad-hoc signed) into mac-app/build/.
# Usage: ./build-app.sh [--install]   (--install copies it to /Applications)
set -eu
cd "$(dirname "$0")"

APP="build/AtomS3 Sniffer.app"
TMP=build/tmp
rm -rf "$APP" "$TMP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$TMP"

for arch in arm64 x86_64; do
  swiftc -parse-as-library -O -swift-version 5 \
    -target "$arch-apple-macos13.0" \
    -o "$TMP/AtomS3Sniffer-$arch" Sources/*.swift
done
lipo -create -output "$APP/Contents/MacOS/AtomS3Sniffer" "$TMP"/AtomS3Sniffer-*

swift make-icon.swift "$TMP/AppIcon.iconset"
iconutil -c icns -o "$APP/Contents/Resources/AppIcon.icns" "$TMP/AppIcon.iconset"
cp Resources/Info.plist "$APP/Contents/Info.plist"

codesign --force --deep -s - "$APP"
rm -rf "$TMP"
echo "Built $PWD/$APP"

if [ "${1:-}" = "--install" ]; then
  rm -rf "/Applications/AtomS3 Sniffer.app"
  cp -R "$APP" /Applications/
  echo "Installed /Applications/AtomS3 Sniffer.app"
fi
