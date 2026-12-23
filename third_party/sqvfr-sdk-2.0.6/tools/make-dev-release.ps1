# Puts a mod's release zip into a local stand-in for its GitHub releases, so you can try your update in the launcher
# before publishing it (README.md "Publishing updates"). Nothing is uploaded: it writes files on this PC only.
#
#   powershell -ExecutionPolicy Bypass -File tools\make-dev-release.ps1 -Zip build\sqvfr-mod-mymod-0.2.0.zip `
#       -Repo you/mymod -Folder C:\sqvfr-dev-releases [-Tag v0.2.0] [-Prerelease]
#
# It writes <Folder>\<owner>\<name>\<tag>\<zip's file name> and adds that release to <Folder>\<owner>\<name>\releases.json
# (GitHub's own JSON, its asset's size and SHA-256 included). Then, in the sim-qvfr.ini beside the launcher, under
# [mods]: developer_mode=1 and developer_releases=<Folder>. The launcher's Check for Updates reads your mod's releases
# from there instead of GitHub (only for a mod whose mod.json "updates" names that repository), and Install takes the
# zip from there, checked as a real update is.
param([Parameter(Mandatory = $true)][string]$Zip,
      [Parameter(Mandatory = $true)][string]$Repo,
      [Parameter(Mandatory = $true)][string]$Folder,
      [string]$Tag = '',
      [switch]$Prerelease)
$ErrorActionPreference = 'Stop'
if ($Repo -notmatch '^[A-Za-z0-9-]{1,39}/[A-Za-z0-9._-]{1,100}$' -or $Repo -match '\.\.') { throw "-Repo is your GitHub repository, owner/name: not '$Repo'" }
$zipItem = Get-Item -LiteralPath $Zip
if ($zipItem.Extension -ne '.zip') { throw "$Zip isn't a zip" }
$name = $zipItem.Name
if (-not $Tag) {
    if ($name -notmatch '-(\d+\.\d+\.\d+[0-9A-Za-z.-]*)\.zip$') { throw "No version in ${name}: pass -Tag v<version>" }
    $Tag = 'v' + $Matches[1]
}
if ($Tag -notmatch '^[A-Za-z0-9._+-]{1,60}$') { throw "-Tag '$Tag' isn't a tag" }
$Folder = [IO.Path]::GetFullPath($Folder)
$repoFolder = Join-Path $Folder ($Repo -replace '/', '\')
$assetFolder = Join-Path $repoFolder $Tag
New-Item -ItemType Directory -Force -Path $assetFolder | Out-Null
$target = Join-Path $assetFolder $name
Copy-Item -LiteralPath $zipItem.FullName -Destination $target -Force
$sha = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash.ToLowerInvariant()

$list = Join-Path $repoFolder 'releases.json'
$releases = @()
if (Test-Path -LiteralPath $list) { $releases = @((Get-Content -LiteralPath $list -Raw | ConvertFrom-Json) | ForEach-Object { $_ }) }  # one release each
$releases = @($releases | Where-Object { $_.tag_name -ne $Tag })
$release = [ordered]@{
    tag_name   = $Tag
    draft      = $false
    prerelease = [bool]$Prerelease
    assets     = @([ordered]@{
        name                 = $name
        size                 = $zipItem.Length
        digest               = "sha256:$sha"
        browser_download_url = "https://github.com/$Repo/releases/download/$Tag/$name"
    })
}
$releases = @([pscustomobject]$release) + $releases  # newest first, as GitHub lists them
[IO.File]::WriteAllText($list, (ConvertTo-Json -InputObject $releases -Depth 6), (New-Object Text.UTF8Encoding $false))  # no BOM, as GitHub's
Write-Host "Release $Tag of $Repo in $repoFolder ($name, $($zipItem.Length) bytes, sha256 $sha)"
Write-Host "In sim-qvfr.ini [mods]: developer_mode=1 and developer_releases=$Folder"
