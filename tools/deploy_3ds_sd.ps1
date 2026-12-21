# Deploy PrincessCrownRecomp.3dsx + game.toml + user-supplied BIOS + disc image to a 3DS microSD.
# Reads the local `bios` and `disc` paths directly from your ignored games/princess_crown/game.toml.
param(
    [string]$SdDrive = 'E:',
    [string]$GameToml = 'games/princess_crown/game.toml',
    [string]$DsxPath = 'out/3ds/PrincessCrownRecomp.3dsx',
    [switch]$SkipDisc
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

if (-not (Test-Path "$SdDrive\")) { throw "SD drive $SdDrive not found." }
if (-not (Test-Path -LiteralPath $DsxPath)) { throw "Built .3dsx not found at $DsxPath. Run .\tools\build_3ds.ps1 first." }
if (-not (Test-Path -LiteralPath $GameToml)) { throw "Missing game declaration: $GameToml. See docs/PRINCESS_CROWN.md." }

$tomlFull = (Resolve-Path -LiteralPath $GameToml).Path
$tomlDir  = Split-Path -Parent $tomlFull
$tomlLines = Get-Content -LiteralPath $tomlFull

$discRel = $null
$biosRel = $null
foreach ($ln in $tomlLines) {
    if ($ln -match '^\s*disc\s*=\s*"([^"]+)"') { $discRel = $Matches[1] }
    if ($ln -match '^\s*bios\s*=\s*"([^"]+)"') { $biosRel = $Matches[1] }
}
if (-not $discRel) { throw "No 'disc = ...' entry found in $GameToml" }
if (-not $biosRel) { throw "No 'bios = ...' entry found in $GameToml" }

$discFull = [System.IO.Path]::GetFullPath((Join-Path $tomlDir $discRel))
$biosFull = [System.IO.Path]::GetFullPath((Join-Path $tomlDir $biosRel))
if (-not (Test-Path -LiteralPath $biosFull)) { throw "BIOS not found at $biosFull" }
if (-not $SkipDisc -and -not (Test-Path -LiteralPath $discFull)) { throw "Disc image not found at $discFull" }

$discFileName = Split-Path -Leaf $discFull
$appDir = "$SdDrive\3ds\PrincessCrownRecomp"
$romDir = "$appDir\rom"
New-Item -ItemType Directory -Force -Path $appDir, $romDir | Out-Null

Copy-Item -Force -LiteralPath $DsxPath -Destination "$appDir\PrincessCrownRecomp.3dsx"
Write-Output "Copied $appDir\PrincessCrownRecomp.3dsx"

if (-not (Test-Path -LiteralPath "$appDir\bios.bin") -or ((Get-Item -LiteralPath "$appDir\bios.bin").Length -ne (Get-Item -LiteralPath $biosFull).Length)) {
    Copy-Item -Force -LiteralPath $biosFull -Destination "$appDir\bios.bin"
    Write-Output "Copied BIOS -> $appDir\bios.bin"
}

$smpcSrc = Join-Path $tomlDir 'smpc.bin'
if ((Test-Path -LiteralPath $smpcSrc) -and -not (Test-Path -LiteralPath "$appDir\smpc.bin")) {
    Copy-Item -Force -LiteralPath $smpcSrc -Destination "$appDir\smpc.bin"
    Write-Output "Copied default smpc.bin -> $appDir\smpc.bin"
}

$fbSrc = 'out/3ds/fastboot_3ds.bin'
if (Test-Path -LiteralPath $fbSrc) {
    Copy-Item -Force -LiteralPath $fbSrc -Destination "$appDir\fastboot_3ds.bin"
    Write-Output "Copied portable fastboot_3ds.bin -> $appDir\fastboot_3ds.bin"
}

# Write 3DS-specific game.toml preserving all module declarations from the user's game.toml
$outLines = foreach ($ln in $tomlLines) {
    if ($ln -match '^\s*disc\s*=') {
        "disc       = `"rom/$discFileName`""
    } elseif ($ln -match '^\s*bios\s*=') {
        'bios       = "bios.bin"'
    } else {
        $ln
    }
}
[System.IO.File]::WriteAllLines("$appDir\game.toml", [string[]]$outLines, [System.Text.UTF8Encoding]::new($false))
Write-Output "Wrote $appDir\game.toml (UTF-8 no BOM)"

if (-not $SkipDisc) {
    $discDir = Split-Path -Parent $discFull
    Copy-Item -Force -LiteralPath $discFull -Destination (Join-Path $romDir $discFileName)
    $copiedTracks = 0
    if ($discFull -match '\.cue$') {
        $cueLines = Get-Content -LiteralPath $discFull
        foreach ($cl in $cueLines) {
            if ($cl -match '^\s*FILE\s+"([^"]+)"') {
                $trackName = $Matches[1]
                $trackSrc  = Join-Path $discDir $trackName
                if (-not (Test-Path -LiteralPath $trackSrc)) { throw "Missing CUE track file: $trackSrc" }
                $trackDst  = Join-Path $romDir $trackName
                $srcLen    = (Get-Item -LiteralPath $trackSrc).Length
                if (-not (Test-Path -LiteralPath $trackDst) -or ((Get-Item -LiteralPath $trackDst).Length -ne $srcLen)) {
                    Write-Output ("Copying {0} ({1:N1} MB)..." -f $trackName, ($srcLen / 1MB))
                    Copy-Item -Force -LiteralPath $trackSrc -Destination $trackDst
                }
                $copiedTracks++
            }
        }
    }
    Write-Output "Disc ready in $romDir ($copiedTracks CUE track file(s) verified)"
}

Write-Output "DEPLOY COMPLETE! Launch Homebrew Launcher on your New 3DS / New 2DS LL -> PrincessCrownRecomp."
