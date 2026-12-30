<#
.SYNOPSIS
  Builds the release zip of the mod from a finished build (run .\build.ps1 first).

.DESCRIPTION
  The zip has the layout of the game folder, so players extract it into the folder that holds AMS2.exe:
    x64\openvr_api.dll                          the mod (proxy)
    x64\qvfr\openvr\openvr_api.dll              the official Valve 0.9.12 DLL ([runtime] path=openvr)
    x64\qvfr\opencomposite\openvr_api.dll       the pinned OpenComposite build ([runtime] path=openxr), with its
                                                licenses and SOURCE.txt
    x64\qvfr\XR_APILAYER_AMS2QVFR_eye_gaze.json OpenXR layer manifest
    x64\qvfr\qvfr_config.exe                    settings GUI
    x64\qvfr\qvfr_config.sh                     starts the settings GUI on Linux in the game's Proton prefix
    x64\qvfr\proxy\openvr_api.dll               spare copy of the proxy (the GUI's Repair)
    x64\qvfr\nvngx_dlss.dll                     NVIDIA DLSS runtime for [dlaa] mode=dlaa (NVIDIA RTX SDKs license in
                                                licenses\nvidia-rtx-sdks-LICENSE.txt)
    x64\qvfr\amd_fidelityfx_*_dx12.dll          AMD's signed FSR runtime for graphics cards without DLSS (AMD's license
                                                in licenses\amd-fsr-sdk-LICENSE.md)
    x64\qvfr\README.md, x64\qvfr\licenses\      README, the mod's license and the third-party licenses
  No qvfr.ini: the proxy and the GUI create the default one, so an update keeps the player's settings.
  Every binary is checked (the Valve and OpenComposite DLLs by MD5, the DLSS and FSR DLLs by SHA256, the spare proxy
  against the proxy). The build must have the DLSS and FSR SDKs (tools\fetch_dlss_sdk.ps1 and tools\fetch_fsr_sdk.ps1
  before .\build.ps1), so that the proxy has both.
  Entries use forward slashes (Compress-Archive in Windows PowerShell 5.1 writes backslashes).

  Without -Label it also builds the Sim-QVFR mod's zip from build\mods\<Config>\ams2-qvfr, which players drop on
  Sim-QVFR's launcher and which its updates find by name (src/sqvfr_mod/mod.json "updates"):
    ams2-sim-qvfr-<version>.zip   the mod's DLL, mod.json, settings.json, icon.png, nvngx_dlss.dll, DLSS5's loader,
                                  openvr_api.dll (the pinned OpenComposite, for players to copy into x64, or Launch
                                  checks' fix; its licenses and SOURCE.txt in opencomposite\), licenses\ and SHA256.txt
                                  over every other file. No AMD FSR DLLs:
                                  the mod takes Sim-QVFR's own, and with them the zip would pass the launcher's 64 MB.
    ams2-qvfr-pdb-<version>.zip   the PDBs of both DLLs, for crash dumps and CPU profiles of that build

.EXAMPLE
  .\tools\package.ps1                 dist\ams2-qvfr-<version>.zip from build\bin\Release
  .\tools\package.ps1 -Label diag     dist\ams2-qvfr-<version>-diag.zip (the diagnostic build, build.ps1 -Diagnostic)
#>
param(
    [string]$Config = "Release",
    [string]$OutDir = "",
    [string]$Label = ""
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

$root = Split-Path $PSScriptRoot -Parent
$build = Join-Path $root "build\bin\$Config\proxy"
if (-not $OutDir) { $OutDir = Join-Path $root "dist" }
$ValveMd5 = "864be5a92276ce2b902b6f3a0f850703"
$OpenCompositeMd5 = "1a89f94450ab870d74b5c20da2e52d85"
$OpenCompositeDir = Join-Path $root "third_party\opencomposite-1.0.1539"
$OpenCompositeCommit = "a27e7e6a64bdcd1eff6b7fba1ea2ea34bcf1273d"
$DlssSdk = Join-Path $root "third_party\dlss-310.9.16"
$DlssSha256 = "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"  # nvngx_dlss.dll 310.9.16 (fetch_dlss_sdk.ps1)
$FsrSdk = Join-Path $root "third_party\fsr-2.4.0"
$FsrSha256 = [ordered]@{  # AMD FSR SDK 2.4.0 (fetch_fsr_sdk.ps1)
    "amd_fidelityfx_loader_dx12.dll"   = "e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb"
    "amd_fidelityfx_upscaler_dx12.dll" = "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace"
}

function Md5($p) { (Get-FileHash $p -Algorithm MD5).Hash.ToLower() }
function Need($p) { if (-not (Test-Path $p)) { throw "$p not found. Run .\build.ps1 first." }; $p }

$cmakeText = Get-Content (Join-Path $root "CMakeLists.txt") -Raw
$version = ([regex]::Match($cmakeText, "project\(\w+ VERSION ([0-9.]+)")).Groups[1].Value
if (-not $version) { throw "No project version in CMakeLists.txt." }
# The pre-release label (QVFR_VERSION_LABEL, e.g. alpha3): the version is then 0.6.0-alpha3, as the GUI shows it.
$versionLabel = ([regex]::Match($cmakeText, 'set\(QVFR_VERSION_LABEL "([0-9A-Za-z.]*)"\)')).Groups[1].Value
if ($versionLabel) { $version = "$version-$versionLabel" }

$proxy = Need (Join-Path $build "openvr_api.dll")
$valve = Need (Join-Path $build "qvfr\openvr\openvr_api.dll")
$oc = Need (Join-Path $build "qvfr\opencomposite\openvr_api.dll")
$manifest = Need (Join-Path $build "qvfr\XR_APILAYER_AMS2QVFR_eye_gaze.json")
$gui = Need (Join-Path $build "qvfr\qvfr_config.exe")
$spare = Need (Join-Path $build "qvfr\proxy\openvr_api.dll")
# DLSS5: the mod's loader for NVIDIA's model (nvngx_dlssnr.dll, which the player downloads; not in the package).
$nrLoader = Need (Join-Path $build "qvfr\nvngx.dll_qvfr_nr.dll")
$dlss = Join-Path $build "qvfr\nvngx_dlss.dll"
if (-not (Test-Path $dlss)) {
    throw "$dlss not found: the build has no DLSS SDK, so the proxy has no DLAA. Run .\tools\fetch_dlss_sdk.ps1, then .\build.ps1."
}
if ((Get-FileHash $dlss -Algorithm SHA256).Hash.ToLower() -ne $DlssSha256) { throw "$dlss is not the pinned NVIDIA DLSS 310.9.16 DLL." }
foreach ($f in $FsrSha256.GetEnumerator()) {
    $p = Join-Path $build "qvfr\$($f.Key)"
    if (-not (Test-Path $p)) {
        throw "$p not found: the build has no AMD FSR SDK. Run .\tools\fetch_fsr_sdk.ps1, then .\build.ps1."
    }
    if ((Get-FileHash $p -Algorithm SHA256).Hash.ToLower() -ne $f.Value) { throw "$p is not the pinned AMD FSR SDK 2.4.0 DLL." }
}
if ((Md5 $valve) -ne $ValveMd5) { throw "$valve is not the official Valve 0.9.12 DLL." }
if ((Md5 $oc) -ne $OpenCompositeMd5) { throw "$oc is not the pinned OpenComposite build (MD5 $OpenCompositeMd5)." }
if ((Md5 $spare) -ne (Md5 $proxy)) { throw "$spare is not the same build as $proxy. Run .\build.ps1 first." }

$sourceTxt = @"
OpenComposite 1.0.1539, the official AppVeyor build of commit $OpenCompositeCommit, unmodified.
License: GNU General Public License v3 (LICENSE.txt), parts under the licenses in the other LICENSE files here.
Complete corresponding source code: https://gitlab.com/znixian/OpenOVR/-/tree/$OpenCompositeCommit
Project: https://gitlab.com/znixian/OpenOVR
"@

# Published path in the zip -> source file (or text, for generated files).
$files = [ordered]@{
    "x64/openvr_api.dll"                           = $proxy
    "x64/qvfr/openvr/openvr_api.dll"               = $valve
    "x64/qvfr/opencomposite/openvr_api.dll"        = $oc
    "x64/qvfr/XR_APILAYER_AMS2QVFR_eye_gaze.json"  = $manifest
    "x64/qvfr/qvfr_config.exe"                     = $gui
    "x64/qvfr/qvfr_config.sh"                      = Need (Join-Path $root "src\config\qvfr_config.sh")
    "x64/qvfr/proxy/openvr_api.dll"                = $spare
    "x64/qvfr/nvngx_dlss.dll"                      = $dlss
    "x64/qvfr/nvngx.dll_qvfr_nr.dll"               = $nrLoader
    "x64/qvfr/amd_fidelityfx_loader_dx12.dll"      = Join-Path $build "qvfr\amd_fidelityfx_loader_dx12.dll"
    "x64/qvfr/amd_fidelityfx_upscaler_dx12.dll"    = Join-Path $build "qvfr\amd_fidelityfx_upscaler_dx12.dll"
    "x64/qvfr/README.md"                           = Need (Join-Path $root "README.md")
    "x64/qvfr/licenses/LICENSE.md"                 = Need (Join-Path $root "LICENSE.md")
    "x64/qvfr/licenses/THIRD_PARTY.md"             = Need (Join-Path $root "THIRD_PARTY.md")
    "x64/qvfr/licenses/minhook-LICENSE.txt"        = Need (Join-Path $root "third_party\minhook\LICENSE.txt")
    "x64/qvfr/licenses/openvr-LICENSE.txt"         = Need (Join-Path $root "third_party\openvr-0.9.12\LICENSE")
    "x64/qvfr/licenses/openxr-sdk-LICENSE.txt"     = Need (Join-Path $root "third_party\openxr-1.1.65\LICENSE")
    "x64/qvfr/licenses/rmlui-LICENSE.txt"          = Need (Join-Path $root "third_party\rmlui-6.3\LICENSE.txt")
    "x64/qvfr/licenses/freetype-FTL.txt"           = Need (Join-Path $root "third_party\freetype-2.15.0\docs\FTL.TXT")
    "x64/qvfr/licenses/inter-OFL.txt"              = Need (Join-Path $root "third_party\fonts\inter\LICENSE.txt")
    "x64/qvfr/licenses/barlowcondensed-OFL.txt"    = Need (Join-Path $root "third_party\fonts\barlowcondensed\OFL.txt")
    "x64/qvfr/licenses/tabler-icons-LICENSE.txt"   = Need (Join-Path $root "third_party\fonts\tabler-icons\LICENSE")
    "x64/qvfr/licenses/nvidia-rtx-sdks-LICENSE.txt" = Need (Join-Path $DlssSdk "LICENSE.txt")
    "x64/qvfr/licenses/amd-fsr-sdk-LICENSE.md"     = Need (Join-Path $FsrSdk "LICENSE.md")
    "x64/qvfr/licenses/nvapi-LICENSE.txt"          = Need (Join-Path $root "third_party\nvapi-r615\License.txt")
}
foreach ($f in Get-ChildItem $OpenCompositeDir -File) { $files["x64/qvfr/opencomposite/$($f.Name)"] = $f.FullName }

New-Item -ItemType Directory -Force $OutDir | Out-Null
$zipPath = Join-Path (Resolve-Path $OutDir) "ams2-qvfr-$version$(if ($Label) { "-$Label" }).zip"
if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
$zip = [System.IO.Compression.ZipFile]::Open($zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($e in $files.GetEnumerator()) {
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $e.Value, $e.Key,
            [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
    $entry = $zip.CreateEntry("x64/qvfr/opencomposite/SOURCE.txt")
    $w = New-Object System.IO.StreamWriter($entry.Open(), (New-Object System.Text.UTF8Encoding $false))
    $w.Write($sourceTxt.Replace("`r`n", "`n").Replace("`n", "`r`n") + "`r`n")
    $w.Dispose()
} finally {
    $zip.Dispose()
}

"Package: $zipPath ($((Get-Item $zipPath).Length) B, version $version)"
"  proxy MD5 $(Md5 $proxy), GUI MD5 $(Md5 $gui), OpenComposite MD5 $(Md5 $oc)"
$check = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
try { $check.Entries | ForEach-Object { "  {0,10}  {1}" -f $_.Length, $_.FullName } } finally { $check.Dispose() }

if ($Label) { return }  # a labelled build (the diagnostic one) has no Sim-QVFR mod zip

# The Sim-QVFR mod: ams2-sim-qvfr-<version>.zip, the mod's folder as Sim-QVFR's launcher adds it (mod.json "updates"
# finds it by that name), with SHA256.txt over every other file. AMD's FSR DLLs stay out: with them the zip would pass
# the launcher's 64 MB limit, and the mod takes Sim-QVFR's own copies. Its PDB and the proxy's go into
# ams2-qvfr-pdb-<version>.zip, a name the "updates" pattern doesn't match.
$modDir = Join-Path $root "build\mods\$Config\ams2-qvfr"
$modDll = Need (Join-Path $modDir "sim-qvfr-ams2-qvfr.dll")
$modJson = Need (Join-Path $modDir "mod.json")
$modOc = Need (Join-Path $modDir "openvr_api.dll")
$modPdb = Need (Join-Path $modDir "sim-qvfr-ams2-qvfr.pdb")
$proxyPdb = Need (Join-Path $build "openvr_api.pdb")
$modDlss = Need (Join-Path $modDir "nvngx_dlss.dll")
if ((Get-FileHash $modDlss -Algorithm SHA256).Hash.ToLower() -ne $DlssSha256) { throw "$modDlss is not the pinned NVIDIA DLSS 310.9.16 DLL." }
if ((Md5 $modOc) -ne $OpenCompositeMd5) { throw "$modOc is not the pinned OpenComposite build (MD5 $OpenCompositeMd5)." }
$modVersion = (Get-Content $modJson -Raw | ConvertFrom-Json).version
if ($modVersion -ne $version) { throw "$modJson has version $modVersion, not $version. Run .\build.ps1 first." }
$dllVersion = [regex]::Match([IO.File]::ReadAllText($modDll, [Text.Encoding]::ASCII), "ams2-qvfr (\S+) \(Sim-QVFR SDK")
if (-not $dllVersion.Success -or $dllVersion.Groups[1].Value -ne $version) {
    throw "$modDll is not version $version. Run .\build.ps1 first."
}

# Path in the mod's folder (as SHA256.txt names it) -> source file.
$modFiles = [ordered]@{
    "sim-qvfr-ams2-qvfr.dll"              = $modDll
    "mod.json"                            = $modJson
    "settings.json"                       = Need (Join-Path $modDir "settings.json")
    "icon.png"                            = Need (Join-Path $modDir "icon.png")
    "nvngx_dlss.dll"                      = $modDlss
    "nvngx.dll_qvfr_nr.dll"               = Need (Join-Path $modDir "nvngx.dll_qvfr_nr.dll")
    "openvr_api.dll"                      = $modOc
    "opencomposite\SOURCE.txt"            = Need (Join-Path $modDir "opencomposite\SOURCE.txt")
    "licenses\LICENSE.md"                 = Need (Join-Path $root "LICENSE.md")
    "licenses\THIRD_PARTY.md"             = Need (Join-Path $root "THIRD_PARTY.md")
    "licenses\sqvfr-sdk-LICENSE.txt"      = Need (Join-Path $root "third_party\sqvfr-sdk-2.0.6\LICENSE")
    "licenses\minhook-LICENSE.txt"        = Need (Join-Path $root "third_party\minhook\LICENSE.txt")
    "licenses\openxr-sdk-LICENSE.txt"     = Need (Join-Path $root "third_party\openxr-1.1.65\LICENSE")
    "licenses\nvidia-rtx-sdks-LICENSE.txt" = Need (Join-Path $DlssSdk "LICENSE.txt")
    "licenses\nvapi-LICENSE.txt"          = Need (Join-Path $root "third_party\nvapi-r615\License.txt")
    "licenses\amd-fsr-sdk-LICENSE.md"     = Need (Join-Path $FsrSdk "LICENSE.md")
}
foreach ($f in Get-ChildItem $OpenCompositeDir -File) { $modFiles["opencomposite\$($f.Name)"] = $f.FullName }
foreach ($f in $modFiles.GetEnumerator()) { if (-not (Test-Path $f.Value)) { throw "$($f.Value) not found." } }

$hashes = [ordered]@{}
foreach ($f in $modFiles.GetEnumerator()) { $hashes[$f.Key] = (Get-FileHash $f.Value -Algorithm SHA256).Hash.ToLower() }
$hashList = (($hashes.GetEnumerator() | ForEach-Object { "$($_.Value)  $($_.Key)" }) -join "`r`n") + "`r`n"

$modZipPath = Join-Path (Resolve-Path $OutDir) "ams2-sim-qvfr-$version.zip"
$pdbZipPath = Join-Path (Resolve-Path $OutDir) "ams2-qvfr-pdb-$version.zip"
foreach ($p in $modZipPath, $pdbZipPath) { if (Test-Path $p) { Remove-Item $p -Force } }
$zip = [System.IO.Compression.ZipFile]::Open($modZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($f in $modFiles.GetEnumerator()) {
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $f.Value, $f.Key.Replace('\', '/'),
            [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
    $entry = $zip.CreateEntry("SHA256.txt")
    $w = New-Object System.IO.StreamWriter($entry.Open(), (New-Object System.Text.ASCIIEncoding))
    $w.Write($hashList)
    $w.Dispose()
} finally {
    $zip.Dispose()
}
$zip = [System.IO.Compression.ZipFile]::Open($pdbZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $modPdb, "sim-qvfr-ams2-qvfr.pdb",
        [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
    [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $proxyPdb, "openvr_api.pdb",
        [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
} finally {
    $zip.Dispose()
}

# The launcher refuses a zip over 64 MiB; stop well before it, so a growing file never ships a zip it refuses.
$modZipSize = (Get-Item $modZipPath).Length
if ($modZipSize -gt 60MB) { throw "$modZipPath is $modZipSize B, over 60 MiB (the launcher takes at most 64 MiB)." }
# Read back: every entry as SHA256.txt says, and nothing else.
$sha = [System.Security.Cryptography.SHA256]::Create()
$check = [System.IO.Compression.ZipFile]::OpenRead($modZipPath)
try {
    $seen = 0
    foreach ($e in $check.Entries) {
        if ($e.FullName -eq "SHA256.txt") { continue }
        $name = $e.FullName.Replace('/', '\')
        $s = $e.Open()
        try { $got = -join ($sha.ComputeHash($s) | ForEach-Object { $_.ToString("x2") }) } finally { $s.Dispose() }
        if ($hashes[$name] -ne $got) { throw "$($e.FullName) in $modZipPath doesn't match its SHA256.txt line." }
        $seen++
    }
    if ($seen -ne $hashes.Count) { throw "$modZipPath holds $seen files, SHA256.txt lists $($hashes.Count)." }
    "Sim-QVFR mod: $modZipPath ($modZipSize B)"
    "  mod DLL SHA256 $($hashes['sim-qvfr-ams2-qvfr.dll']); symbols: $pdbZipPath ($((Get-Item $pdbZipPath).Length) B)"
    $check.Entries | ForEach-Object { "  {0,10}  {1}" -f $_.Length, $_.FullName }
} finally {
    $check.Dispose()
    $sha.Dispose()
}
