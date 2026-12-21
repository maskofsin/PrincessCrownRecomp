# Rebuild Princess Crown AOT C shards and link runner/PrincessCrownRecomp.exe.
param(
    [ValidateSet('-O1','-O2','-O3')][string]$AotOpt = '-O1',
    [int]$AotJobs = 6,
    [switch]$SkipEmit
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

if (-not $SkipEmit) {
    & .\recompiler\saturnrecomp.exe emit games\princess_crown\game.toml
    if ($LASTEXITCODE -ne 0) { throw 'saturnrecomp emit failed' }
}

& powershell -NoProfile -ExecutionPolicy Bypass -File tools/build_runtime.ps1 `
    -ObjectDir out/pcrown-aot-obj `
    -AotManifest games/princess_crown/gen/pcrown_aot_manifest.txt `
    -AotOpt $AotOpt `
    -AotJobs $AotJobs `
    -Output runner/PrincessCrownRecomp.exe `
    -BootOutput runner/pcrown_boot_aot.exe
if ($LASTEXITCODE -ne 0) { throw 'PrincessCrownRecomp build failed' }
