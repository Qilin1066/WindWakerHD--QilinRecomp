# Third-party notices

Libraries the build fetches (pinned, never committed) carry their own licences in their sources. This file holds the notices for third-party work whose compiled form is committed here.

## App icon: "The Legend Of Zelda The Wind Waker Dock Icon" by LexiLoo826

The launcher's and the app's icon (`tools/player-kit/launcher/icon/`, and `launcher.ico`, the macOS `AppIcon.icns`, the iOS `AppIcon.png` and the Linux kit's `icon.png` made from it) is "The Legend Of Zelda The Wind Waker Dock Icon" by [LexiLoo826](https://www.deviantart.com/lexiloo826), https://www.deviantart.com/lexiloo826/art/The-Legend-Of-Zelda-The-Wind-Waker-Dock-Icon-1083701762, used as the artist allows ("feel free to use, just please credit me!"). © 2024 LexiLoo826. It is not under this project's licence. The artwork is built from Nintendo's art and logo; *The Legend of Zelda* and *The Wind Waker* are trademarks of Nintendo, and this project is not affiliated with or endorsed by Nintendo. See `tools/player-kit/launcher/icon/CREDITS.md`.

## AMD FidelityFX Super Resolution 1.0

`host/src/shaders.inc`'s `kFsrEasuFrag` and `kFsrRcasFrag` are compiled from `host/shaders/fsr_easu.frag` and `fsr_rcas.frag` with AMD's `ffx_a.h` and `ffx_fsr1.h`, which `tools/build_shaders.py` fetches from https://github.com/GPUOpen-Effects/FidelityFX-FSR at commit a21ffb8f6c13233ba336352bdff293894c706575.

Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
