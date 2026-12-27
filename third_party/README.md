# Third-party dependencies

Vendored into the repo (no submodules), only the files we need. Downloaded 2026-10-30.

| Directory | Source | Version (commit) | License | Used for |
|---|---|---|---|---|
| `openvr-2.15.6/` | https://github.com/ValveSoftware/openvr | v2.15.6 (`0924064316de3effbcd1acf1e309182a2deb1c05`) | BSD-3-Clause (`LICENSE`) | headers and `openvr_api.dll` for the tools; `IVRSystem_026`, `IVRInput_011` definitions |
| `openvr-0.9.12/` | https://github.com/ValveSoftware/openvr | v0.9.12 (`b4bf24578bec10d5dc6eb14f91b98e71d5f7ee1b`) | BSD-3-Clause (`LICENSE`) | interfaces used by AMS2; DLL for the gaze test in `legacy` mode and for the proxy |
| `minhook/` | https://github.com/TsudaKageyu/minhook | v1.3.4 (`c3fcafdc10146beb5919319d0683e44e3c30d537`) | BSD-2-Clause (`LICENSE.txt`) | hooks in the AMS2 executable (later milestones) |
| `openxr-1.1.65/` | https://github.com/KhronosGroup/OpenXR-SDK | release-1.1.65 (`24a1f2b92d212501a2b1b8d30ffd53abf55fcfa8`), headers `openxr.h`, `openxr_platform.h`, `openxr_platform_defines.h`, `openxr_loader_negotiation.h` only; downloaded 2026-11-02 | Apache-2.0 OR MIT (SPDX in the headers; `LICENSE`) | the OpenXR API layer in the proxy (gaze on the OpenXR path) |
| `opencomposite-1.0.1539/` | https://gitlab.com/znixian/OpenOVR (official AppVeyor build, https://ci.appveyor.com/project/ZNix/openovr) | 1.0.1539, commit `a27e7e6a64bdcd1eff6b7fba1ea2ea34bcf1273d` ("Set Quest ModelNumber_string prop to Oculus Quest"; the revision string in the DLL), unmodified 64-bit `openvr_api.dll` (2 447 872 B, MD5 `1a89f94450ab870d74b5c20da2e52d85`), tested in the game on the OpenXR path; license files from that commit; added 2026-11-03 | GPLv3 (`LICENSE.txt`; parts BSD/MIT: `LICENSE_OPENVR.txt`, `LICENSE_INIH.txt`, `LICENCE_BUILD_UTIL.txt`, `LICENCE_DEBUG_BREAK.txt`); source: https://gitlab.com/znixian/OpenOVR/-/tree/a27e7e6a64bdcd1eff6b7fba1ea2ea34bcf1273d | the backend of `[runtime] path=openxr`, shipped in the package as `x64\qvfr\opencomposite\openvr_api.dll` |
| `rmlui-6.3/` | https://github.com/mikke89/RmlUi | 6.3 (`ba95ffe8bfb6370efb2cdcca927eaad4710c5413`), without `Samples/` (only its `CMakeLists.txt`), `Tests/`, `Dependencies/`; downloaded 2026-11-02 | MIT (`LICENSE.txt`) | the settings GUI (`src/config`), static, Win32 + DX11 backend |
| `freetype-2.15.0/` | https://github.com/freetype/freetype | VER-2-15-0 (`37515cf56ba3349656049edbed89ffc6f6466f2d`), `builds/`, `include/`, `src/`, `CMakeLists.txt` and the licenses only; downloaded 2026-11-02 | FreeType License (`docs/FTL.TXT`; the package's documentation must credit The FreeType Project) or GPLv2 | the RmlUi font engine, static, without zlib/png/bzip2/brotli/harfbuzz |
| `fonts/barlowcondensed/` | https://github.com/google/fonts (`ofl/barlowcondensed`) | commit `5297014cc3f0048aa4bbef1e6a246833f4ccc93c`; SemiBold, Bold, ExtraBold; downloaded 2026-11-02 | SIL Open Font License 1.1 (`OFL.txt`) | page title, menu, buttons and values of the RmlUi GUI, embedded in the exe |
| `fonts/inter/` | https://github.com/rsms/inter | v4.1, `extras/ttf/Inter-Regular.ttf`, `-Medium.ttf`, `-SemiBold.ttf` from `Inter-4.1.zip`; downloaded 2026-11-02 | SIL Open Font License 1.1 (`LICENSE.txt`) | text of the RmlUi GUI, embedded in the exe |
| `fonts/tabler-icons/` | https://github.com/tabler/tabler-icons (npm `@tabler/icons-webfont`) | 3.49.0, `dist/fonts/tabler-icons.ttf` cut to the used glyphs as `tabler-icons-qvfr.ttf` (6 KB) with fontTools 4.55.3: `python -m fontTools.subset tabler-icons.ttf --unicodes=eb3f,eab1,ed30,f02a,ea9a,f22f,ea06,eb20,ed23,edef,eaa2,ea48,ec1c,ec90,f6d7,ed35,eef7,ea5f --no-hinting --layout-features="" --notdef-outline` (toggle-right, gauge, aspect-ratio, focus-centered, eye, arrows-move, alert-triangle, settings, activity, files, file-text, bug, brand-github, brand-youtube, sparkles, picture-in-picture, stack-2, chevron-down); downloaded 2026-11-02, picture-in-picture added 2026-11-29, stack-2 and chevron-down added 2026-12-26 | MIT (`LICENSE`) | section and menu icons of the RmlUi GUI; a new icon means cutting the font again with its codepoint |
| `nvapi-r615/` | https://github.com/NVIDIA/nvapi | R615 (`70d337db9186e968eab622f7e786de7e437faf3d`), `nvapi.h`, `nvapi_lite_*.h` and `amd64/nvapi64.lib` only; downloaded 2026-11-06 | MIT (`License.txt`, SPDX in the headers) | NVIDIA Multi-View Rendering (`NvAPI_D3D_SetMultiViewMode`, `NvAPI_D3D11_Create*ShaderEx`) in the MVR test |
| `nvof-5.0/` | NVIDIA Optical Flow SDK 5.0, taken from https://github.com/jp7677/dxvk-nvapi (`inc/nvofapi/`) | commit `5c7b8b28c1657b8eccb1ca71d377de6ecc47cc25`, `nvOpticalFlowCommon.h` and `nvOpticalFlowD3D11.h` only; downloaded 2026-12-13 | MIT (SPDX in the headers) | frame generation's optical flow (`src/proxy/framegen_flow.cpp`); the driver's `nvofapi64.dll` is loaded at run time |
| `sqvfr-sdk-2.0.6/` | https://github.com/Williem3/Sim-QVFR (release v2.0.6, `sqvfr-sdk-2.0.6.zip`, release commit `41bf11a28e1d564f4e1fb233d71dfa3e64471327`) | 2.0.6, mod ABI 1: `include/` (`mod_api.h`, `mod.hpp`, `mod_status.hpp`, `mod_multi_view.hpp`), `cmake/SqvfrMod.cmake`, `schemas/`, `templates/`, `tools/make-dev-release.ps1`, `README.md`, `AGENTS.md`, `VERSION` only (without the examples, `symbols/` and the OpenXR headers: those are in `openxr-1.1.65/`); downloaded 2026-12-21 | MIT (`LICENSE`) | the Sim-QVFR mod (`src/sqvfr_mod/`): `sqvfr_add_mod` builds `sim-qvfr-ams2-qvfr.dll` and its zip, `mod_api.h` and `mod.hpp` give its entry; `schemas/mod.schema.json` checks its `mod.json` |

Optional and not in git: `dlss-310.9.16/` (https://github.com/NVIDIA/DLSS, tag v310.9.16, NVIDIA RTX SDKs license in its
`LICENSE.txt`): `include/` headers, `lib/nvsdk_ngx_s.lib` and `lib/nvsdk_ngx_s_dbg.lib`, `bin/nvngx_dlss.dll`. The license allows
distribution only as object code inside an application, so the SDK stays out of git (`.gitignore`); with it the proxy builds
DLAA (`[dlaa]`), without it the proxy builds without DLAA. `tools/fetch_dlss_sdk.ps1` downloads exactly these files from the
NVIDIA repository and checks their pinned SHA256 (CI runs it before the build; `tools/package.ps1` needs the DLL and puts it
into the release zip with the license).

Optional and not in git: `fsr-2.4.0/` (https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag v2.4.0, commit
`7539ae8b6568ad29ed78a753404351daf3b5cca7`, AMD's license in its `LICENSE.md`): the API headers in `api/include/` and
`upscalers/include/` (AMD's layout, `ffx_upscale.h` includes `../../api/include`), AMD's signed
`bin/amd_fidelityfx_loader_dx12.dll` (2.3.0.4555) and `bin/amd_fidelityfx_upscaler_dx12.dll` (FSR 4.1.2 and 3.1.x
providers). The license allows redistribution of the runtime in binary form only, and the upscaler is 57 MB, so the SDK
stays out of git (`.gitignore`); with it the proxy builds the AMD FSR upscaler of DLAA (`[dlaa] upscaler`) and the
`qvfr_fsr_check` test, and the build copies both DLLs into `qvfr\`. `tools/fetch_fsr_sdk.ps1` downloads exactly these
files and checks their pinned SHA256 (CI runs it before the build; `tools/package.ps1` needs both DLLs and puts them into
the release zip with the license).

`openvr-0.9.12/bin/win64/openvr_api.dll` has the same MD5 (`864be5a92276ce2b902b6f3a0f850703`)
as the game's original `x64\openvr_api.dll`, so the game ships the unmodified Valve DLL.
