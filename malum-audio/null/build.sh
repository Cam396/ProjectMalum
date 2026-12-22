#!/bin/bash
# Build MalumNullAudio.driver (the null CoreAudio output device) and the probe tools on an Apple silicon Mac.
# Output goes to build/malum-audio/ in the repo, or to $MALUM_OUT_DIR.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
OUT="${MALUM_OUT_DIR:-$PROJECT/build/malum-audio}"
if [[ "$(uname -s)" != Darwin ]]; then
  echo "MalumNullAudio builds on macOS with the command line tools. See malum-audio/README.md." >&2
  exit 1
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"
# Same CPU baseline as the rest of Malum's user space: the Pi 5's Cortex-A76.
CFLAGS=(-arch arm64 -mcpu=cortex-a76 -mmacosx-version-min=15.0 -isysroot "$SDK" -std=c17 -O2 -g
  -Wall -Wextra -Werror -fvisibility=hidden)

# The linker records the time of each object file for the debugger, which would give every build new code hashes.
export ZERO_AR_DATE=1

NAME=MalumNullAudio
BUNDLE="$OUT/$NAME.driver"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources" "$OUT/obj"
# Compile and link separately so clang doesn't drop a .dSYM inside the bundle.
"$CC" "${CFLAGS[@]}" -c "$HERE/$NAME.c" -o "$OUT/obj/$NAME.o"
"$CC" "${CFLAGS[@]}" -bundle -Wl,-exported_symbol,_${NAME}_Create \
  "$OUT/obj/$NAME.o" -framework CoreFoundation -framework IOKit -o "$BUNDLE/Contents/MacOS/$NAME"
cp "$HERE/Info.plist" "$BUNDLE/Contents/Info.plist"
plutil -lint -s "$BUNDLE/Contents/Info.plist"
cp "$PROJECT/LICENSE" "$BUNDLE/Contents/Resources/LICENSE"
# Sign the whole bundle so the seal covers Info.plist and the licence too.
codesign --force --sign - --timestamp=none "$BUNDLE"
codesign --verify --strict "$BUNDLE"

PROBE="$OUT/malum-null-audio-probe"
"$CC" "${CFLAGS[@]}" -c "$HERE/null_audio_probe.c" -o "$OUT/obj/null_audio_probe.o"
"$CC" "${CFLAGS[@]}" "$OUT/obj/null_audio_probe.o" -framework CoreAudio -framework CoreFoundation -o "$PROBE"
codesign --force --sign - --timestamp=none "$PROBE"

AUDIO_PROBE="$OUT/malum-audio-probe"
"$CC" "${CFLAGS[@]}" -c "$HERE/../probe/audio_probe.c" -o "$OUT/obj/audio_probe.o"
"$CC" "${CFLAGS[@]}" "$OUT/obj/audio_probe.o" -framework CoreAudio -framework CoreFoundation \
  -framework CoreGraphics -framework IOKit -o "$AUDIO_PROBE"
codesign --force --sign - --timestamp=none "$AUDIO_PROBE"

# The plug-in withdraws its device when the HDMI one exists. Check both cases here against IOKit classes this
# Mac certainly has and has not.
"$CC" "${CFLAGS[@]}" "$HERE/null_presence_test.c" -framework CoreAudio -framework CoreFoundation \
  -o "$OUT/obj/null_presence_test"
for want in 0:IOPlatformExpertDevice 1:MalumHdmiAudioDevice; do
  "$CC" "${CFLAGS[@]}" -DNA_REAL_DEVICE_CLASS="\"${want#*:}\"" -bundle "$HERE/$NAME.c" \
    -framework CoreFoundation -framework IOKit -o "$OUT/obj/$NAME-test-${want%%:*}"
  "$OUT/obj/null_presence_test" "$OUT/obj/$NAME-test-${want%%:*}" "${want%%:*}"
done

cdhash() { codesign -d -vvv "$1" 2>&1 | sed -n 's/^CDHash=//p'; }
echo "BUNDLE=$BUNDLE"
echo "ARCHS=$(lipo -archs "$BUNDLE/Contents/MacOS/$NAME")"
echo "CDHASH_DRIVER=$(cdhash "$BUNDLE")"
echo "PROBE=$PROBE"
echo "CDHASH_PROBE=$(cdhash "$PROBE")"
echo "AUDIO_PROBE=$AUDIO_PROBE"
echo "CDHASH_AUDIO_PROBE=$(cdhash "$AUDIO_PROBE")"
