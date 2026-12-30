# Third-party software

AMS2 QVFR itself is licensed under the PolyForm Noncommercial License 1.0.0 ([LICENSE.md](LICENSE.md)). It ships with
and is built from the third-party software below. In the release package the license texts are in `x64\qvfr\licenses\`,
and OpenComposite's next to its DLL in `x64\qvfr\opencomposite\`. Versions and download details of the vendored sources:
[third_party/README.md](third_party/README.md).

## What each file of the package contains

| File in the game folder | Third-party parts | License |
|---|---|---|
| `x64\openvr_api.dll` (the mod, also as the spare copy `x64\qvfr\proxy\openvr_api.dll`) | MinHook 1.3.4; OpenVR SDK headers; OpenXR SDK headers; the soft focus edge curve of Quad-Views-Foveated; the focus filters CAS (AMD FidelityFX) and LumaSharpen (SweetFX); NVIDIA DLSS SDK 310.9.16 (NGX static library, object code); NVIDIA NVAPI R615; NVIDIA Optical Flow SDK 5.0 headers; the DLSS5 bridge of nr-bridge; the AMD FSR backend, its D3D12 bridge and the frame generation of Sim-QVFR; for the tuning panel RmlUi 6.3, FreeType 2.15.0 and the fonts Inter 4.1 and Barlow Condensed | BSD-2-Clause; BSD-3-Clause; Apache-2.0 OR MIT; MIT; MIT; NVIDIA RTX SDKs License; MIT; MIT; MIT; PolyForm Noncommercial 1.0.0; MIT, FreeType License, SIL Open Font License 1.1 |
| `x64\qvfr\nvngx.dll_qvfr_nr.dll` | The loader of the mod for NVIDIA's DLSS5 model, ported from nr-bridge | MIT (notice below) |
| `x64\qvfr\nvngx_dlss.dll` | NVIDIA DLSS 310.9.16 runtime, unmodified | NVIDIA RTX SDKs License (see below) |
| `x64\qvfr\amd_fidelityfx_loader_dx12.dll`, `x64\qvfr\amd_fidelityfx_upscaler_dx12.dll` | The runtime of the AMD FSR SDK 2.4.0, unmodified and signed by AMD | AMD's license (see below) |
| `x64\qvfr\openvr\openvr_api.dll` | Valve OpenVR 0.9.12, unmodified (the same file AMS2 ships) | BSD-3-Clause |
| `x64\qvfr\opencomposite\openvr_api.dll` | OpenComposite 1.0.1539, unmodified official build | GPLv3 (see below) |
| `x64\qvfr\qvfr_config.exe` | RmlUi 6.3; FreeType 2.15.0; fonts Inter 4.1, Barlow Condensed and Tabler Icons 3.49.0 (cut to the used glyphs) | MIT; FreeType License; SIL Open Font License 1.1 (Inter, Barlow Condensed); MIT (Tabler Icons) |

The Sim-QVFR mod's zip, `ams2-sim-qvfr-<version>.zip` (the folder `mods\ams2-qvfr\` of Sim-QVFR once added), has the
license texts in `licenses\`:

| File in the mod's folder | Third-party parts | License |
|---|---|---|
| `sim-qvfr-ams2-qvfr.dll` (the mod) | Sim-QVFR SDK 2.0.6 headers; MinHook 1.3.4; OpenXR SDK headers; NVIDIA DLSS SDK 310.9.16 (NGX static library, object code); NVIDIA NVAPI R615; NVIDIA Optical Flow SDK 5.0 headers; the DLSS5 bridge of nr-bridge; the AMD FSR backend and its D3D12 bridge of Sim-QVFR | MIT; BSD-2-Clause; Apache-2.0 OR MIT; NVIDIA RTX SDKs License; MIT; MIT; MIT; PolyForm Noncommercial 1.0.0 |
| `nvngx.dll_qvfr_nr.dll` | The loader of the mod for NVIDIA's DLSS5 model, ported from nr-bridge | MIT (notice below) |
| `nvngx_dlss.dll` | NVIDIA DLSS 310.9.16 runtime, unmodified | NVIDIA RTX SDKs License (see below) |
| `openvr_api.dll` | OpenComposite 1.0.1539, unmodified official build, for players to copy into the game's `x64` folder (its licenses and `SOURCE.txt` in `opencomposite\`) | GPLv3 (see below) |

The mod's zip has no AMD FSR runtime: the mod loads the one Sim-QVFR ships (`amd_fidelityfx_*_dx12.dll` in Sim-QVFR's
own folder), signed by AMD, unmodified.

## Components

- **Sim-QVFR SDK** 2.0.6 by Williem3, https://github.com/Williem3/Sim-QVFR (`third_party/sqvfr-sdk-2.0.6/`): the mod
  interface headers and CMake helper the Sim-QVFR mod is built with. MIT, `sqvfr-sdk-LICENSE.txt`.

- **MinHook** by Tsuda Kageyu, https://github.com/TsudaKageyu/minhook. BSD-2-Clause, `minhook-LICENSE.txt`.
- **OpenVR SDK** by Valve Corporation, https://github.com/ValveSoftware/openvr (0.9.12 DLL and headers, 2.15.6 headers).
  BSD-3-Clause, `openvr-LICENSE.txt`.
- **OpenXR SDK** headers by The Khronos Group, https://github.com/KhronosGroup/OpenXR-SDK. Apache-2.0 OR MIT,
  `openxr-sdk-LICENSE.txt`.
- **Quad-Views-Foveated** by Matthieu Bucchianeri, https://github.com/mbucchia/Quad-Views-Foveated. The curve of the soft
  edge between the focus and the outer view in the mod's composition shader follows its `ProjectionPS.hlsl`. MIT License,
  notice below.
- **FidelityFX CAS** by Advanced Micro Devices, https://github.com/GPUOpen-Effects/FidelityFX-CAS. The CAS focus filter in
  the mod's composition shader follows its sharpen-only filter. MIT License, notice below.
- **SweetFX** by CeeJay.dk, https://github.com/CeeJayDK/SweetFX. The LumaSharpen focus filter in the mod's composition
  shader follows its `LumaSharpen.fx`. MIT License, notice below. The FXAA2 filter is the mod's own code of the algorithm
  by Timothy Lottes (NVIDIA).
- **OpenComposite** (OpenOVR) by ZNix and contributors, https://gitlab.com/znixian/OpenOVR. Shipped unmodified as the
  backend of `[runtime] path=openxr`: the official AppVeyor build 1.0.1539 of commit
  `a27e7e6a64bdcd1eff6b7fba1ea2ea34bcf1273d`. GNU General Public License v3 (`opencomposite\LICENSE.txt`), with parts under
  the licenses in the other files of that folder. The complete corresponding source code of this build is at
  https://gitlab.com/znixian/OpenOVR/-/tree/a27e7e6a64bdcd1eff6b7fba1ea2ea34bcf1273d (with its submodules). The mod only
  loads this DLL; it is not part of the mod's code and may be replaced by another OpenComposite build.
- **RmlUi** by Michael R. P. Ragazzon and contributors, https://github.com/mikke89/RmlUi. MIT, `rmlui-LICENSE.txt`.
- **FreeType**, https://freetype.org. FreeType License, `freetype-FTL.txt`. Portions of this software are copyright ©
  2026 The FreeType Project (https://freetype.org). All rights reserved.
- **Inter** by Rasmus Andersson, https://github.com/rsms/inter. SIL Open Font License 1.1, `inter-OFL.txt`.
- **Barlow Condensed** by Jeremy Tribby, https://github.com/google/fonts (`ofl/barlowcondensed`). SIL Open Font License
  1.1, `barlowcondensed-OFL.txt`.
- **NVIDIA NVAPI** R615 by NVIDIA Corporation, https://github.com/NVIDIA/nvapi. NVIDIA Multi-View Rendering
  (`[mvr] mode=mvr`) calls it through its static library `nvapi64.lib`, linked into `openvr_api.dll`. MIT,
  `nvapi-LICENSE.txt`.
- **nr-bridge** by LowPopLabs, https://github.com/lowpoplabs/nr-bridge. The DLSS5 bridge in `openvr_api.dll` (device,
  shared textures and the model's parameters) follows its direct engine, and `nvngx.dll_qvfr_nr.dll` is a port of its
  forwarder. MIT License, notice below. NVIDIA's DLSS5 model (`nvngx_dlssnr.dll`) is not part of the package.
- **Sim-QVFR** by Williem3, https://github.com/Williem3/Sim-QVFR. The AMD FSR backend (`src/render/fsr.*`) and its D3D12
  bridge (`src/render/d3d12_bridge.*`) are ported from it. So are Automatic of 2x frame generation and the
  warp that draws the generated frames (`src/proxy/framegen.*`, `framegen_auto.h`, `framegen_warp.*`,
  `src/proxy/shaders/framegen_warp.hlsl`), with their tests in `src/proxy_smoke/framegen_smoke.cpp`, and the
  sampling CPU profiler (`src/proxy/cpu_profile.*`, its test `src/proxy_smoke/cpu_profile_smoke.cpp`). PolyForm Noncommercial
  License 1.0.0, the same license as the mod's (`LICENSE.md`).
  Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
- **AMD FSR SDK** 2.4.0 by Advanced Micro Devices, https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK (tag
  `v2.4.0`). The optional AMD FSR upscaler of the mod's DLAA (`[dlaa] upscaler`) is built with the SDK's API headers
  and loads AMD's signed runtime (`amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`) from
  `x64\qvfr\` at run time, unmodified. AMD's license (`amd-fsr-sdk-LICENSE.md`) allows
  redistribution in binary form only, without reverse engineering, with its copyright notice and disclaimers.
  AMD FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc.; the mod is not sponsored or endorsed by AMD.
- **NVIDIA Optical Flow SDK** 5.0 by NVIDIA Corporation, headers only, taken from
  https://github.com/jp7677/dxvk-nvapi (`inc/nvofapi`). Frame generation calls the optical flow unit of NVIDIA graphics
  cards through them; the driver's `nvofapi64.dll` is loaded at run time and is not part of the package. MIT License, notice
  below.
- **Tabler Icons** by Paweł Kuna, https://github.com/tabler/tabler-icons. MIT, `tabler-icons-LICENSE.txt`.
- **NVIDIA DLSS SDK** 310.9.16 by NVIDIA Corporation, https://github.com/NVIDIA/DLSS (tag `v310.9.16`). The mod's optional
  DLAA (`[dlaa] mode=dlaa`) uses NVIDIA DLSS: the NGX static library is linked into `openvr_api.dll` and the DLSS runtime
  `nvngx_dlss.dll` ships unmodified in `x64\qvfr\`. Licensed under the NVIDIA RTX SDKs License
  (`nvidia-rtx-sdks-LICENSE.txt`), not under the mod's license: you may not reverse engineer, decompile, disassemble,
  modify or redistribute these NVIDIA parts on their own, and the license's limitations of warranty and liability apply.
  NVIDIA DLSS runs only on NVIDIA RTX graphics cards. NVIDIA and DLSS are trademarks of NVIDIA Corporation; the mod is not
  sponsored or endorsed by NVIDIA.

## NVIDIA Optical Flow SDK headers license notice

```
Copyright (c) 2018-2024 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: MIT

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
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```

## nr-bridge license notice

```
MIT License

Copyright (c) 2026 LowPopLabs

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
```

## Quad-Views-Foveated license notice

```
MIT License

Copyright (c) 2022-2023 Matthieu Bucchianeri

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
```

## FidelityFX CAS license notice

```
MIT License

Copyright (c) 2017-2019 Advanced Micro Devices, Inc. All rights reserved.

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
```

## SweetFX license notice

```
MIT License

Copyright (c) 2014 CeeJayDK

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
```
