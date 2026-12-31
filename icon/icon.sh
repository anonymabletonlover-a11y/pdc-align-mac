#!/bin/bash
# Draws the icon and compiles it for all appearances of macOS. Needs Xcode; the
# results are kept in app/, so build.sh does not.
set -euo pipefail
cd "$(dirname "$0")"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
mkdir -p AppIcon.icon/Assets
swift icon.swift AppIcon.icon/Assets
xcrun actool "$PWD/AppIcon.icon" --compile "$OUT" --app-icon AppIcon --platform macosx \
    --target-device mac --minimum-deployment-target 14.0 \
    --output-partial-info-plist "$OUT/partial.plist" --errors --warnings > /dev/null
cp "$OUT/Assets.car" "$OUT/AppIcon.icns" ../app/
