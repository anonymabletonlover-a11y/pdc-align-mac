#!/bin/bash
# Builds and tests everything, then writes build/PDC Align.app.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
APP="$BUILD/PDC Align.app"
PROFILES="$APP/Contents/Resources/profiles"

if ! SDKROOT="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null)"; then
    echo "Xcode Command Line Tools are required." >&2
    echo "Run: xcode-select --install" >&2
    exit 1
fi
export SDKROOT
CXX="$(xcrun --sdk macosx --find clang++)"
SWIFTC="$(xcrun --sdk macosx --find swiftc)"
COMMON=(-std=c++17 -O2 -Wall -Wextra -Werror -fblocks -arch arm64
        -mmacosx-version-min=14.0 -isysroot "$SDKROOT")
SWIFT=(-O -swift-version 5 -target arm64-apple-macosx14.0)

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$PROFILES" "$BUILD/test_app_source"

"$CXX" "${COMMON[@]}" "$ROOT/tests/test_transport.cpp" -o "$BUILD/test_transport"
"$BUILD/test_transport"

"$CXX" "${COMMON[@]}" -dynamiclib -fPIC -fno-exceptions -fno-rtti \
    -install_name "@rpath/libPDCAlign.dylib" -Wl,-dead_strip \
    "$ROOT/src/pdc_align_mac.cpp" -o "$PROFILES/Live-12.4.15.dylib"
codesign --force --sign - "$PROFILES/Live-12.4.15.dylib"

cp "$ROOT"/app/profiles/*.conf "$PROFILES/"
cp "$ROOT/app/Info.plist" "$APP/Contents/"
cp "$ROOT/app/AppIcon.icns" "$APP/Contents/Resources/"
cp "$ROOT/LICENSE" "$APP/Contents/Resources/LICENSE.txt"
"$SWIFTC" "${SWIFT[@]}" "$ROOT"/app/*.swift -o "$APP/Contents/MacOS/PDC Align"

cp "$ROOT/tests/test_app.swift" "$BUILD/test_app_source/main.swift"
"$SWIFTC" "${SWIFT[@]}" "$ROOT/app/Core.swift" "$BUILD/test_app_source/main.swift" -o "$BUILD/test_app"
"$BUILD/test_app" "$PROFILES"

codesign --force --sign - "$APP"
codesign --verify --deep --strict "$APP"
echo "Built: $APP"
