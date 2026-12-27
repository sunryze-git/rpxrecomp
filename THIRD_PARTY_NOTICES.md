# Third-party notices and acknowledgements

The source code in this repository is licensed under GPL-2.0-or-later (see [LICENSE](LICENSE)). The
combined Linux AppImage binary links Apache-2.0 OpenSSL and LGPL-3.0 Qt, so the packaged binary is
distributed under GPL-3.0-or-later terms as permitted by the "or later" clause of GPL-2.0-or-later.

This repository also includes third-party fonts and Wayland protocol definitions, builds against
third-party header-only libraries, and implements published post-processing shader algorithms.

## Bundled in this repository

### Inter font (`ui/fonts/`)

The Inter font files in `ui/fonts/` are distributed under the SIL Open Font License 1.1. The full license
text is in [ui/fonts/OFL.txt](ui/fonts/OFL.txt).

### Wayland protocol XML files (`ui/wayland/`)

`ui/wayland/pointer-constraints-unstable-v1.xml` and `ui/wayland/relative-pointer-unstable-v1.xml` are
upstream `wayland-protocols` specifications used by `wayland-scanner` to generate C client bindings compiled
into Cafe on Linux.

- Copyright (c) 2014 Jonas Ådahl; Copyright (c) 2015 Red Hat Inc.
- License: MIT/Expat (full copyright and permission notice is embedded at the top of each XML file)

## Shader algorithms in `runtime/gx2_vk_filter.cpp`

`runtime/gx2_vk_filter.cpp` contains GLSL rewrites of the following published algorithms. The upstream
license notices are included below.

### AMD FidelityFX Super Resolution 1.0 (EASU and RCAS) and Contrast Adaptive Sharpening (CAS)

Upstream projects:
- https://github.com/GPUOpen-Effects/FidelityFX-FSR (`license.txt`: `Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.`)
- https://github.com/GPUOpen-Effects/FidelityFX-CAS (`LICENSE.txt`: `Copyright (c) 2020 Advanced Micro Devices, Inc. All rights reserved.`; `ffx-cas/ffx_cas.h`: `Copyright (c) 2017-2019 Advanced Micro Devices, Inc. All rights reserved.`)

```text
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
Copyright (c) 2020 Advanced Micro Devices, Inc. All rights reserved.
Copyright (c) 2017-2019 Advanced Micro Devices, Inc. All rights reserved.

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
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

### NVIDIA FXAA 3.11 (quality preset 39)

Upstream reference: `Fxaa3_11.h` (NVIDIA GameWorks release, by Timothy Lottes).

```text
Copyright (c) 2014-2015, NVIDIA CORPORATION. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
 * Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
 * Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.
 * Neither the name of NVIDIA CORPORATION nor the names of its
   contributors may be used to endorse or promote products derived
   from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS ``AS IS'' AND ANY
EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Header-only build dependencies

These libraries are compiled into the host binary at build time and are not vendored in this repository:

- **Vulkan Memory Allocator (VMA)** (`vk_mem_alloc.h`, included by `runtime/gx2_vk_device.h`)
  - Upstream project: https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator
  - License: MIT License (Copyright (c) 2017-2025 Advanced Micro Devices, Inc.)
- **Vulkan Headers** (`vulkan/vulkan.h`)
  - Upstream project: https://github.com/KhronosGroup/Vulkan-Headers
  - License: Apache-2.0 OR MIT (Copyright The Khronos Group Inc.; upstream `LICENSE.md` links to the Apache-2.0
    and MIT license texts)

When building the Linux AppImage, `copy_licenses` in `packaging/linux/assemble.sh` copies this file, the
repository `LICENSE`, bundled font and Wayland XML notices, Rust crate license files, Qt SPDX SBOMs, Debian
package copyright files (including `libvulkan-memory-allocator-dev`), and upstream license files for FFmpeg,
SDL3, Vulkan Headers, Vulkan Loader and the AppImage runtime under `usr/share/licenses/cafe/`.

## Acknowledgements

Parts of the runtime and loader reference public documentation and prior open-source Wii U projects:

- **decaf-emu** (https://github.com/decaf-emu/decaf-emu) for Wii U kernel, IPC and socket behavior references
- **Cemu** (https://github.com/cemu-project/Cemu) for RPX patch checksum compatibility (`moduleMatches`) and graphic pack patch format conventions
- **wut** (https://github.com/devkitPro/wut) for public Wii U OS headers and homebrew toolchain support used in hardware tests
