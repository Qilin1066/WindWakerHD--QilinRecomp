# Third-party notices

Libraries the build fetches (pinned, never committed) carry their own licences in their sources. This file holds the notices for third-party work whose compiled form is committed here.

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
