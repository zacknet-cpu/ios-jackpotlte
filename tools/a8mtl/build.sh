#!/bin/bash
# a8mtl (P13 phase 3 smoke test) for arm64 iOS 16, on Linux with clang + ld64.lld (as jackpotlte-fix)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/a8mtl}
clang --target=arm64-apple-ios16.0 -O2 -Wall -Wextra -Werror -fno-stack-protector -fno-builtin -nostdlib \
    -c "$here/a8mtl.c" -o "$out.o"
ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -execute -e _main -adhoc_codesign \
    -o "$out" "$out.o" "$here/libSystem.tbd" "$here/libobjc.tbd"
rm -f "$out.o"
echo "$out: $(stat -c %s "$out") bytes"
