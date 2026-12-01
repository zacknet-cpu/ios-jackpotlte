#!/bin/bash
# a8-t1-probe: arm64 iOS 16 dylib, built like netxfer/a8netd (clang + ld64.lld, ad-hoc signed).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); out=${1:-$here/a8t1.dylib}
sdk=${SDK:-$HOME/sdk/theos-sdks/iPhoneOS16.5.sdk}; fix=$here/../jackpotlte-fix
clang --target=arm64-apple-ios16.0 -O2 -Wall -Werror -fno-builtin -nostdlib -c "$here/t1.c" -o "$out.o"
ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -undefined dynamic_lookup -dylib -install_name /private/var/mobile/Library/a8t1.dylib \
    -adhoc_codesign -o "$out" "$out.o" "$fix/libSystem.tbd" "$fix/libobjc.tbd" "$fix/Foundation.tbd" "$fix/CoreFoundation.tbd"
rm -f "$out.o"; file "$out"; sha256sum "$out"
