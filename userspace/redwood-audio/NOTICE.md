# userspace/redwood-audio: where it comes from

`jesvi/audio_plugin.c`, `jesvi/redwood_audio.h` and `jesvi/audio_plugin.plist` are copied
unchanged from Jesvi-iOS / HakiOS (github.com/jesvi-eulah/Jesvi-iOS, userland/src/, fetched
2026-11-28), licensed MIT for userland/src:

    MIT License

    Copyright (c) 2025-2026 the HakiOS authors

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

`build.sh` is ours. The kernel side is xnu/patches/0242 (bsd/dev/a8_audio.c), same ABI.
