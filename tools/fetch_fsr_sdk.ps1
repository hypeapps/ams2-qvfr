<#
.SYNOPSIS
  Downloads the parts of the AMD FSR SDK that the proxy's FSR needs into third_party\fsr-2.4.0\.

.DESCRIPTION
  The SDK stays out of git: its license allows redistribution of AMD's signed runtime in binary form only, and the
  upscaler DLL is 57 MB. Source: the public AMD repository https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK at
  tag v2.4.0 (commit 7539ae8b6568ad29ed78a753404351daf3b5cca7, "AMD FSR SDK 2.4.0"). Every file is checked against a
  pinned SHA256; a file that is already there with the right hash is not downloaded again. With the SDK in place CMake
  builds FSR into the proxy and copies the two signed DLLs next to it into qvfr\.

  Layout (ours <- AMD's):
    api\include\..., upscalers\include\... <- the same under Kits\FidelityFX (ffx_upscale.h includes ../../api)
    bin\amd_fidelityfx_loader_dx12.dll     <- Kits\FidelityFX\signedbin (loader 2.3.0.4555, signed by AMD)
    bin\amd_fidelityfx_upscaler_dx12.dll   <- Kits\FidelityFX\signedbin (FSR 4.1.2 and 3.1.x providers, signed by AMD)
    LICENSE.md                             <- Kits\FidelityFX\docs\license.md

.EXAMPLE
  .\tools\fetch_fsr_sdk.ps1
#>
param([string]$Dest)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Dest) { $Dest = Join-Path $root "third_party\fsr-2.4.0" }
$Tag = "v2.4.0"
$Base = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/$Tag/Kits/FidelityFX"

# local path, path under Kits/FidelityFX in the AMD repository, SHA256
$Files = @(
    @("LICENSE.md",                           "docs/license.md",                            "32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb"),
    @("api/include/ffx_api.h",                "api/include/ffx_api.h",                      "4d9dcf243ef5efbf03340a02f16b51a22053243a22e8a9a0b3ce91c26982b4bf"),
    @("api/include/ffx_api_types.h",          "api/include/ffx_api_types.h",                "53f07c113a9ba493f297656e4481b6539aed0afc9f3cc8da682aa477d270c46c"),
    @("api/include/ffx_api_loader.h",         "api/include/ffx_api_loader.h",               "18d1901dbbc881e8131b91c65ad44bb3b4a1de6c31435d5b75236f16727ba80e"),
    @("api/include/dx12/ffx_api_dx12.h",      "api/include/dx12/ffx_api_dx12.h",            "c9afbc3c4c673723e9e5369a666f0ff54560543b5a93537f8ff453bf1c3bf530"),
    @("upscalers/include/ffx_upscale.h",      "upscalers/include/ffx_upscale.h",            "13091e7fe5fd9c82b1fb7c044b9f08f664d9653f599d2ea500738709236fca4d"),
    @("bin/amd_fidelityfx_loader_dx12.dll",   "signedbin/amd_fidelityfx_loader_dx12.dll",   "e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb"),
    @("bin/amd_fidelityfx_upscaler_dx12.dll", "signedbin/amd_fidelityfx_upscaler_dx12.dll", "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace")
)

function Sha256([string]$path) { (Get-FileHash $path -Algorithm SHA256).Hash.ToLowerInvariant() }

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$got = 0
foreach ($f in $Files) {
    $local = Join-Path $Dest $f[0]
    if ((Test-Path $local) -and (Sha256 $local) -eq $f[2]) { continue }
    New-Item -ItemType Directory -Force (Split-Path $local) | Out-Null
    $tmp = "$local.download"
    $old = $ProgressPreference
    $ProgressPreference = "SilentlyContinue"  # the progress bar makes Invoke-WebRequest very slow in Windows PowerShell
    try { Invoke-WebRequest -Uri "$Base/$($f[1])" -OutFile $tmp -UseBasicParsing } finally { $ProgressPreference = $old }
    $hash = Sha256 $tmp
    if ($hash -ne $f[2]) {
        Remove-Item $tmp -Force
        throw "$($f[1]) from FidelityFX-SDK $Tag has SHA256 $hash, expected $($f[2])."
    }
    Move-Item $tmp $local -Force
    $got++
}
"AMD FSR SDK $Tag in $Dest ($($Files.Count) files checked, $got downloaded)."
