#!/bin/bash
# SPDX-License-Identifier: MIT
# P10 audio step 1 (build only): HakiOS / Jesvi-iOS's RedwoodAudio HAL plug-in (jesvi/,
# MIT, NOTICE.md), unchanged: it presents the iPhone X's "Speaker" to Apple's VirtualAudio
# router and writes 48 kHz S16LE stereo to /dev/redwood-audio, which kernel 0242 makes with
# boot-arg a8audio=1 (a recording sink; console "audio save").
#   userspace/redwood-audio/build.sh [OUT]   (macOS, iPhoneOS SDK)
# Product: OUT/RedwoodAudio.driver (bundle, ad-hoc signed) and its .tar. Install (needs the
# user: it is outside /private/var): /Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver, with
# VirtualAudio.plugin back in that folder (it is in HAL.disabled on this phone).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
cc=$(xcrun --sdk iphoneos --find clang)
rm -rf "$out"; mkdir -p "$out/RedwoodAudio.driver"
"$cc" -target arm64-apple-ios16.0 -isysroot "$sdk" -O2 -Wall -bundle \
	-I"$here/jesvi" -o "$out/RedwoodAudio.driver/RedwoodAudio" "$here/jesvi/audio_plugin.c" \
	-framework CoreFoundation
cp "$here/jesvi/audio_plugin.plist" "$out/RedwoodAudio.driver/Info.plist"
codesign -s - -f "$out/RedwoodAudio.driver"
(cd "$out" && tar cf RedwoodAudio.driver.tar RedwoodAudio.driver)
{
	echo "=== RedwoodAudio build: from ${GITHUB_SHA:-local} (run ${GITHUB_RUN_ID:-local}) ==="
	shasum -a 256 "$out/RedwoodAudio.driver/RedwoodAudio" "$out/RedwoodAudio.driver.tar"
	file "$out/RedwoodAudio.driver/RedwoodAudio"
	otool -L "$out/RedwoodAudio.driver/RedwoodAudio" | tail -n +2
	nm -gU "$out/RedwoodAudio.driver/RedwoodAudio" | grep -i create || true
	strings "$out/RedwoodAudio.driver/RedwoodAudio" | grep '/dev/redwood' || true
} | tee "$out/build-record.txt"
