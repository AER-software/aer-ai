#!/bin/sh
# Builds the iPhone/iPad companion (C17) for the iOS Simulator, or for devices with SDK=iphoneos.
# Usage: packaging/ios/build.sh [OUT_DIR]   (env SDK=iphonesimulator|iphoneos)
# Device builds still need the user's own signing identity; this script signs ad hoc only.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$ROOT/build-ios}
SDKN=${SDK:-iphonesimulator}
SDKP=$(xcrun --sdk "$SDKN" --show-sdk-path)
TGT=arm64-apple-ios17.0$([ "$SDKN" = iphonesimulator ] && echo -simulator || true)
APP=$OUT/aer-ai.app
mkdir -p "$OUT/obj" "$APP"
SRCS="src/core/json.c src/api/client.c src/platform/proc.c src/remote/policy.c src/policy/decision.c src/ui/ui.c src/platform/apple/cg_canvas.c src/platform/apple/app_ios.c"
OBJS=""
for f in $SRCS; do
  o="$OUT/obj/$(basename "$f" .c).o"
  xcrun clang -target "$TGT" -isysroot "$SDKP" -std=c17 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror \
    -fstack-protector-strong -I"$ROOT/include" -I"$ROOT/src" -DAA_VERSION='"0.1.0"' -c "$ROOT/$f" -o "$o"
  OBJS="$OBJS $o"
done
xcrun clang -target "$TGT" -isysroot "$SDKP" $OBJS -o "$APP/aer-ai-ios" \
  -framework UIKit -framework Foundation -framework CoreGraphics -framework CoreText -framework Security -lobjc -Wl,-dead_strip
cp "$ROOT/packaging/ios/Info.plist" "$APP/Info.plist"
codesign --force --sign - --timestamp=none "$APP" >/dev/null
echo "$APP"
