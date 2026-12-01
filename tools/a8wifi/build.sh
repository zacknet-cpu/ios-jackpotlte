#!/bin/bash
# a8wifi for arm64 iOS 16 (clang + ld64.lld + .tbd stubs, as tools/a8mtl)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/a8wifi}
clang --target=arm64-apple-ios16.0 -O2 -Wall -Wextra -Wno-unused-parameter -fno-stack-protector -fno-builtin -nostdlib \
    -c "$here/a8wifi.c" -o "$out.o"
ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -execute -e _main -adhoc_codesign \
    -o "$out" "$out.o" "$here/libSystem.tbd"
rm -f "$out.o"
echo "$out: $(stat -c %s "$out") bytes"
