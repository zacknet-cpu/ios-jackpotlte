#!/bin/bash
# a8-loc-hook: arm64 iOS 16 dylib for locationd (built like a8-bt-hook: clang + ld64.lld, ad-hoc signed).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/loch.dylib}
clang --target=arm64-apple-ios16.0 -O2 -Wall -Werror -fno-builtin -fno-stack-protector -fno-omit-frame-pointer -nostdlib -c "$here/loch.c" -o "$out.o"
ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -dylib -install_name /private/var/loch.dylib \
    -adhoc_codesign -o "$out" "$out.o" "$here/libSystem.tbd"
rm -f "$out.o"; file "$out"; sha256sum "$out"
