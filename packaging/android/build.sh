#!/bin/sh
# Builds the Android phone/tablet companion (C17, NativeActivity) as a debug-signed APK for arm64.
# Usage: packaging/android/build.sh [OUT_DIR]   (env ANDROID_SDK_ROOT, NDK_VERSION, FREETYPE_SRC)
# The APK is signed with a local debug key made in OUT_DIR; a store release needs the user's own key.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$ROOT/build-android}
SDK=${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}
NDK=$SDK/ndk/${NDK_VERSION:-28.2.13676358}
BT=$SDK/build-tools/35.0.0
JAR=$SDK/platforms/android-35/android.jar
API=29
FT=${FREETYPE_SRC:-$OUT/_deps/freetype-2.13.3}
TC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin
CC="$TC/aarch64-linux-android$API-clang"
mkdir -p "$OUT/obj" "$OUT/apk/lib/arm64-v8a"
# FreeType (C), static, with only zlib from the NDK
if [ ! -f "$OUT/ft/libfreetype.a" ]; then
  cmake -S "$FT" -B "$OUT/ft" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=$API \
    -DCMAKE_BUILD_TYPE=Release -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON -DFT_DISABLE_BROTLI=ON -DFT_REQUIRE_ZLIB=ON >/dev/null
  cmake --build "$OUT/ft" -j 8 >/dev/null
fi
SRCS="src/core/json.c src/api/client.c src/platform/proc.c src/remote/policy.c src/policy/decision.c src/ui/ui.c src/platform/linux/sw_canvas.c src/platform/android/app_android.c"
OBJS=""
for f in $SRCS; do
  o="$OUT/obj/$(basename "$f" .c).o"
  "$CC" -std=c17 -O2 -fPIC -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror -fstack-protector-strong -D_FORTIFY_SOURCE=2 \
    -I"$ROOT/include" -I"$ROOT/src" -I"$FT/include" -I"$NDK/sources/android/native_app_glue" -DAA_VERSION='"0.1.0"' -c "$ROOT/$f" -o "$o"
  OBJS="$OBJS $o"
done
# the NDK's own glue (C) between NativeActivity callbacks and android_main
"$CC" -std=c17 -O2 -fPIC -c "$NDK/sources/android/native_app_glue/android_native_app_glue.c" -o "$OUT/obj/glue.o"
"$CC" -shared $OBJS "$OUT/obj/glue.o" "$OUT/ft/libfreetype.a" -o "$OUT/apk/lib/arm64-v8a/libaerai.so" \
  -u ANativeActivity_onCreate -landroid -llog -lz -lm -Wl,-z,relro,-z,now -Wl,-z,max-page-size=16384 -Wl,--gc-sections -s
"$BT/aapt2" link -o "$OUT/unsigned.apk" -I "$JAR" --manifest "$ROOT/packaging/android/AndroidManifest.xml"
(cd "$OUT/apk" && zip -q -r "$OUT/unsigned.apk" lib)
"$BT/zipalign" -f -P 16 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
KS=$OUT/debug.keystore
[ -f "$KS" ] || keytool -genkeypair -keystore "$KS" -storepass android -keypass android -alias debug -keyalg RSA -keysize 2048 -validity 3650 \
  -dname "CN=aer ai debug" >/dev/null 2>&1
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android --out "$OUT/aer-ai.apk" "$OUT/aligned.apk"
echo "$OUT/aer-ai.apk"
