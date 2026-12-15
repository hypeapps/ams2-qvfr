<#
.SYNOPSIS
  Switches AMS2 between the standalone ams2-qvfr (the openvr_api.dll proxy) and Sim-QVFR (OpenComposite in x64\).

.DESCRIPTION
  Only x64\openvr_api.dll changes; qvfr.ini, the proxy's other files and Sim-QVFR's settings stay as they are.
    standalone: x64\openvr_api.dll is the proxy, from its spare copy x64\qvfr\proxy\openvr_api.dll (the file the
                settings GUI's Repair puts back; tools\install_proxy.ps1 keeps it up to date).
    sim-qvfr:   x64\openvr_api.dll is the pinned OpenComposite, x64\qvfr\opencomposite\openvr_api.dll: the game reaches
                OpenXR and Sim-QVFR's layer without the proxy, and the Sim-QVFR mod runs (start the game from Sim-QVFR's
                launcher). The proxy stays in x64\qvfr\proxy\ for the way back.
  Every switch asks for confirmation (-Confirm:$false skips it). The game must be closed. A file in x64\ that is neither
  of the two (Valve's DLL, another OpenComposite build) is not overwritten: the script stops and says what it is.

.EXAMPLE
  .\tools\switch-ams2.ps1 -Status
  .\tools\switch-ams2.ps1 -To sim-qvfr
  .\tools\switch-ams2.ps1 -To standalone
#>
[CmdletBinding(SupportsShouldProcess = $true, ConfirmImpact = 'High')]
param(
    [string]$GameDir = "D:\Steam\steamapps\common\Automobilista 2",
    [ValidateSet("standalone", "sim-qvfr")][string]$To = "",
    [switch]$Status
)

$ErrorActionPreference = "Stop"  # a failed copy must stop the script, not report success
$x64 = Join-Path $GameDir "x64"
$dll = Join-Path $x64 "openvr_api.dll"
$proxy = Join-Path $x64 "qvfr\proxy\openvr_api.dll"
$oc = Join-Path $x64 "qvfr\opencomposite\openvr_api.dll"
$launcherBackup = Join-Path $x64 "openvr_api.dll.sim-qvfr-backup"  # Sim-QVFR's launcher keeps SteamVR's file here

function Md5($p) {
    $WhatIfPreference = $false  # reading a hash is no change, also under -WhatIf
    if (-not (Test-Path $p)) { return $null }
    (Get-FileHash -Algorithm MD5 $p).Hash.ToLower()
}

# What x64\openvr_api.dll is now: standalone, sim-qvfr, or a description of another file.
function Mode() {
    $h = Md5 $dll
    if (-not $h) { return "missing" }
    if ($h -eq (Md5 $proxy)) { return "standalone" }
    if ($h -eq (Md5 $oc)) { return "sim-qvfr" }
    return "other file ($((Get-Item $dll).Length) B, MD5 $h)"
}

# Sim-QVFR's OpenXR layer as registered (implicit layers: 0 = enabled).
function SimQvfrLayer() {
    foreach ($root in "HKCU:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit", "HKLM:\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit") {
        $key = Get-Item $root -ErrorAction SilentlyContinue
        if (-not $key) { continue }
        foreach ($name in $key.GetValueNames()) {
            if ($name -match "XR_APILAYER_SIM_qvfr\.json$") {
                return "$name ($(if ($key.GetValue($name) -eq 0) { 'enabled' } else { 'disabled' }))"
            }
        }
    }
    return "not registered"
}

function Show-Status {
    "Game folder: $x64"
    "  mode (x64\openvr_api.dll)      : " + (Mode)
    "  qvfr\proxy\openvr_api.dll      : " + $(if (Test-Path $proxy) { "present (MD5 $(Md5 $proxy))" } else { "missing" })
    "  qvfr\opencomposite\openvr_api  : " + $(if (Test-Path $oc) { "present (MD5 $(Md5 $oc))" } else { "missing" })
    "  openvr_api.dll.sim-qvfr-backup : " + $(if (Test-Path $launcherBackup) { "present (MD5 $(Md5 $launcherBackup))" } else { "none" })
    "  Sim-QVFR OpenXR layer          : " + (SimQvfrLayer)
}

if (-not (Test-Path $x64)) { throw "Folder $x64 does not exist" }
if ($Status -or -not $To) { Show-Status; return }

$running = Get-Process -Name "AMS2", "AMS2AVX" -ErrorAction SilentlyContinue
if ($running) { throw "The game is running ($($running.Name -join ', ')). Close it and run the script again." }

$source = if ($To -eq "standalone") { $proxy } else { $oc }
if (-not (Test-Path $source)) {
    throw "$source is missing: install the mod first (tools\install_proxy.ps1 or the release zip)."
}
$now = Mode
if ($now -eq $To) { "Already $To."; Show-Status; return }
if ($now -ne "standalone" -and $now -ne "sim-qvfr" -and $now -ne "missing") {
    throw "x64\openvr_api.dll is neither the proxy nor the pinned OpenComposite ($now); not overwriting it."
}
if ($PSCmdlet.ShouldProcess($dll, "Switch AMS2 from $now to $To (copy $source)")) {
    Copy-Item -Force $source $dll
    if ((Md5 $dll) -ne (Md5 $source)) { throw "The copy of $source to $dll does not match it." }
    "Switched to $To."
    if ($To -eq "sim-qvfr") { "Start AMS2 from Sim-QVFR's launcher; .\tools\switch-ams2.ps1 -To standalone goes back." }
}
Show-Status
