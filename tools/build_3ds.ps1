# Build PrincessCrownRecomp for New Nintendo 3DS / New 2DS LL (.3dsx).
# Requires devkitPro (3ds-dev: devkitARM, libctru, citro2d, citro3d, 3dstools).
#
# Examples:
#   .\tools\build_3ds.ps1 -AotMode all -AotOpt -O2 -OverlayOpt -Os  # Recommended: all 38 AOT modules (main=-O2, overlays=-Os)
#   .\tools\build_3ds.ps1                                           # Main executable AOT only
#   .\tools\build_3ds.ps1 -AotMode none                             # Interpreter-only baseline for benchmarking
param(
    [ValidateSet('main','all','none')][string]$AotMode = 'main',
    [ValidateSet('-Os','-O1','-O2')][string]$AotOpt = '-Os',
    [ValidateSet('-Os','-O1','-O2')][string]$OverlayOpt = '-Os',
    [int]$AotJobs = 6,
    [string]$DevkitPro = '',
    [string]$OutputDir = 'out/3ds'
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

if (-not $DevkitPro) {
    foreach ($cand in @($env:DEVKITPRO, 'C:\devkitPro', 'D:\devkitPro')) {
        if ($cand -and (Test-Path "$cand\devkitARM\bin\arm-none-eabi-gcc.exe")) {
            $DevkitPro = $cand
            break
        }
    }
}
if (-not $DevkitPro -or -not (Test-Path "$DevkitPro\devkitARM\bin\arm-none-eabi-gcc.exe")) {
    throw @"
devkitPro / devkitARM not found!
Download and run the official devkitPro installer from:
  https://github.com/devkitPro/installer/releases
and select '3DS Development' (installs devkitARM, libctru, citro2d, citro3d, 3dstools).
Set DEVKITPRO or pass -DevkitPro <path> if installed outside C:\devkitPro.
"@
}

$dkArm   = "$DevkitPro\devkitARM"
$libctru = "$DevkitPro\libctru"
$tools   = "$DevkitPro\tools\bin"
$gcc     = "$dkArm\bin\arm-none-eabi-gcc.exe"
$sizeExe = "$dkArm\bin\arm-none-eabi-size.exe"
$3dsx    = "$tools\3dsxtool.exe"
$smdh    = "$tools\smdhtool.exe"

foreach ($req in @($gcc, $3dsx, "$libctru\include\3ds.h", "$libctru\include\citro2d.h", "$libctru\include\citro3d.h")) {
    if (-not (Test-Path $req)) { throw "Missing devkitPro 3DS component: $req" }
}

$env:PATH = "$dkArm\bin;$tools;$env:PATH"

$objDir       = "$OutputDir\obj-$AotMode"
$aotObjDir    = "$OutputDir\aot-fast-$AotOpt"
$ovlObjDir    = "$OutputDir\aot-fast-$OverlayOpt"
New-Item -ItemType Directory -Force -Path $OutputDir, $objDir, $aotObjDir, $ovlObjDir | Out-Null

$archFlags = @(
    '-march=armv6k', '-mtune=mpcore', '-mfloat-abi=hard', '-mtp=soft',
    '-D__3DS__', '-DARM11', '-DSATURN_3DS_FAST',
    '-ffunction-sections', '-fdata-sections',
    "-I$libctru/include",
    '-Irunner/include',
    '-Irecompiler/include',
    '-Iexternal/sh2-recomp-core/common'
)
$coreFlags = @('-O3', '-fomit-frame-pointer', '-flto', '-std=c11', '-Wall', '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-format') + $archFlags
$aotFlags  = @($AotOpt, '-fomit-frame-pointer', '-std=c11', '-w') + $archFlags
$ovlFlags  = @($OverlayOpt, '-fomit-frame-pointer', '-std=c11', '-w') + $archFlags

$coreSources = @(
    'runner/src/bus.c',
    'runner/src/scu_dsp.c',
    'runner/src/sh2_interp.c',
    'runner/src/sh2_aot.c',
    'runner/src/bios.c',
    'runner/src/cdblock.c',
    'runner/src/vdp1.c',
    'runner/src/debugview.c',
    'runner/src/vdp2.c',
    'runner/src/m68k.c',
    'runner/src/m68k_bus.c',
    'runner/src/scsp.c',
    'runner/src/scsp_dsp.c',
    'runner/src/sound.c',
    'runner/src/png.c',
    'runner/src/smpc.c',
    'runner/src/savestate.c',
    'runner/src/runtime_settings.c',
    'runner/src/frontend_3ds.c',
    'recompiler/src/disc.c',
    'recompiler/src/game_config.c',
    'external/sh2-recomp-core/common/sh2_decoder.c'
)

Write-Output "=== Compiling SaturnRecomp 3DS core ($($coreSources.Count) files) ==="
$coreObjects = @()
foreach ($src in $coreSources) {
    $name = [IO.Path]::GetFileNameWithoutExtension($src)
    $obj  = "$objDir\$name.o"
    $coreObjects += $obj
    & $gcc @coreFlags -c $src -o $obj
    if ($LASTEXITCODE -ne 0) { throw "Core compile failed: $src" }
}

$aotObjects = @()
$manifestPath = 'games/princess_crown/gen_3ds/pcrown_aot_manifest.txt'
if (-not (Test-Path $manifestPath)) {
    $manifestPath = 'games/princess_crown/gen/pcrown_aot_manifest.txt'
}
if ($AotMode -ne 'none') {
    if (-not (Test-Path $manifestPath)) { throw "Missing AOT manifest: $manifestPath" }
    $allAot = @(Get-Content $manifestPath | Where-Object { $_ -and $_.Trim() -ne '' })
    if ($AotMode -eq 'main') {
        $aotFiles = @($allAot | Where-Object { $_ -match 'pcrown_main_' })
    } else {
        $aotFiles = $allAot
    }

    $hdrTime = (Get-Item 'runner/include/sh2_aot.h').LastWriteTimeUtc
    $satTime = (Get-Item 'runner/include/saturn.h').LastWriteTimeUtc
    if ($satTime -gt $hdrTime) { $hdrTime = $satTime }

    Write-Output "=== Compiling Princess Crown AOT ($AotMode`: $($aotFiles.Count) files; main=$AotOpt overlays=$OverlayOpt, jobs=$AotJobs) ==="
    $jobs = @()
    $compiled = 0
    function Wait-AotJob($job) {
        $job.Proc.WaitForExit()
        $rc = $job.Proc.ExitCode
        if ($rc -ne 0) {
            $errText = if (Test-Path $job.Err) { Get-Content $job.Err -Raw } else { '' }
            throw "3DS AOT compile failed (exit $rc): $($job.File)`n$errText"
        }
        if (Test-Path $job.Err) { Remove-Item $job.Err -Force -ErrorAction SilentlyContinue }
    }

    foreach ($af in $aotFiles) {
        $an = [IO.Path]::GetFileNameWithoutExtension($af)
        $isMain = ($af -match 'pcrown_main_')
        $dirUse = if ($isMain) { $aotObjDir } else { $ovlObjDir }
        $flgUse = if ($isMain) { $aotFlags } else { $ovlFlags }
        $ao = "$dirUse\$an.o"
        $aotObjects += $ao
        if ((Test-Path $ao) -and ((Get-Item $ao).LastWriteTimeUtc -ge (Get-Item $af).LastWriteTimeUtc) -and ((Get-Item $ao).LastWriteTimeUtc -ge $hdrTime)) {
            continue
        }
        $errFile = "$dirUse\$an.err"
        $p = Start-Process -FilePath $gcc -ArgumentList ($flgUse + @('-c', $af, '-o', $ao)) -NoNewWindow -RedirectStandardError $errFile -PassThru
        $null = $p.Handle
        $jobs += [PSCustomObject]@{ Proc = $p; File = $af; Err = $errFile }
        $compiled++
        if ($jobs.Count -ge $AotJobs) {
            Wait-AotJob $jobs[0]
            $jobs = @($jobs | Select-Object -Skip 1)
        }
    }
    foreach ($j in $jobs) { Wait-AotJob $j }
    Write-Output "AOT objects ready: $($aotObjects.Count) total ($compiled freshly compiled)"
}

$elfOut  = "$OutputDir\PrincessCrownRecomp.elf"
$smdhOut = "$OutputDir\PrincessCrownRecomp.smdh"
$dsxOut  = "$OutputDir\PrincessCrownRecomp.3dsx"

$rspFile = "$objDir\link.rsp"
($coreObjects + $aotObjects) | ForEach-Object { $_.Replace('\', '/') } | Set-Content -Path $rspFile -Encoding ASCII

$linkFlags = @(
    "-specs=$dkArm/arm-none-eabi/lib/3dsx.specs",
    '-march=armv6k', '-mtune=mpcore', '-mfloat-abi=hard', '-mtp=soft',
    '-O3', '-flto=auto',
    '-Wl,--gc-sections',
    "-L$libctru/lib"
)
$libs = @('-lcitro2d', '-lcitro3d', '-lctru', '-lm')

Write-Output "=== Linking $elfOut ==="
& $gcc @linkFlags "@$rspFile" @libs -o $elfOut
if ($LASTEXITCODE -ne 0) { throw "3DS ELF link failed" }

if (Test-Path $sizeExe) { & $sizeExe $elfOut }

$smdhArgs = @()
if (Test-Path $smdh) {
    $iconPng = "$libctru\default_icon.png"
    if (Test-Path $iconPng) {
        & $smdh --create "Princess Crown Recomp" "Sega Saturn AOT Runtime for New 3DS" "SaturnRecomp" $iconPng $smdhOut
        if ($LASTEXITCODE -eq 0 -and (Test-Path $smdhOut)) {
            $smdhArgs = @("--smdh=$smdhOut")
        }
    }
}

Write-Output "=== Packing $dsxOut ==="
& $3dsx $elfOut $dsxOut @smdhArgs
if ($LASTEXITCODE -ne 0) { throw "3dsxtool failed" }

$sz = (Get-Item $dsxOut).Length
Write-Output ("SUCCESS: Built $dsxOut ({0:N2} MB)" -f ($sz / 1MB))
