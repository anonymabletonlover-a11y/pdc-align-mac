#!/bin/bash
# Builds and tests everything, then writes build/PDC Align.app.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
APP="$BUILD/PDC Align.app"
LIBRARY="$APP/Contents/Resources/libPDCAlign.dylib"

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

# Foundation: see src/live_layout.cpp.
LINK=(-framework CoreFoundation "-Wl,-needed_framework,Foundation")

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$BUILD/test_app_source"

"$CXX" "${COMMON[@]}" "$ROOT/tests/test_transport.cpp" -o "$BUILD/test_transport"
"$BUILD/test_transport"
"$CXX" "${COMMON[@]}" "$ROOT/tests/test_import_boost.cpp" -framework CoreFoundation -o "$BUILD/test_import_boost"
"$BUILD/test_import_boost" > "$BUILD/test_import_boost.log"
tail -1 "$BUILD/test_import_boost.log"

# Run this one by hand inside a copy of Live, see the comment in the test.
"$CXX" "${COMMON[@]}" -dynamiclib "$ROOT/src/live_layout.cpp" "$ROOT/tests/test_layout.cpp" \
    "${LINK[@]}" -o "$BUILD/test_layout.dylib"
codesign --force --sign - "$BUILD/test_layout.dylib"

# PDC_FLAGS=-DPDC_MEASURE turns the loading time report on by default.
"$CXX" "${COMMON[@]}" ${PDC_FLAGS:-} -dynamiclib -fPIC -fno-exceptions -fno-rtti \
    -install_name "@rpath/libPDCAlign.dylib" -Wl,-dead_strip \
    "$ROOT"/src/*.cpp "${LINK[@]}" -o "$LIBRARY"
codesign --force --sign - "$LIBRARY"

cp "$ROOT/app/Info.plist" "$APP/Contents/"
cp "$ROOT/app/AppIcon.icns" "$ROOT/app/Assets.car" "$APP/Contents/Resources/"
cp "$ROOT/LICENSE" "$APP/Contents/Resources/LICENSE.txt"
"$SWIFTC" "${SWIFT[@]}" "$ROOT"/app/*.swift -o "$APP/Contents/MacOS/PDC Align"

cp "$ROOT/tests/test_app.swift" "$BUILD/test_app_source/main.swift"
"$SWIFTC" "${SWIFT[@]}" "$ROOT/app/Core.swift" "$BUILD/test_app_source/main.swift" -o "$BUILD/test_app"
"$BUILD/test_app" "$LIBRARY"

codesign --force --sign - "$APP"
codesign --verify --deep --strict "$APP"
echo "Built: $APP"
