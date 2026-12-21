# Build the runtime with a reusable object cache and optional CPU/audio gameplay PGO.
# Example:
#   ./tools/build_runtime.ps1 -Profile generate
#   ./tools/benchmark_runtime.ps1 -Exe out/runtime-build/saturnwin.exe -Game <game.toml>
#   ./tools/build_runtime.ps1 -Profile use
# Keep ObjectDir stable between generation and use; regenerate after core edits.
param(
    [ValidateSet('off','generate','use')][string]$Profile='off',
    [string]$ObjectDir='out/runtime-build/obj',
    [string]$ProfileDir='out/runtime-build/profile',
    [string]$Output='out/runtime-build/saturnwin.exe',
    [string]$BootOutput='out/runtime-build/saturnboot.exe',
    [string]$AotManifest='',
    [string]$AotOpt='-O1',
    [int]$AotJobs=6
)
$ErrorActionPreference='Continue'
Set-Location (Split-Path -Parent $PSScriptRoot)
$mingw=$env:SATURN_MINGW_BIN
if(-not $mingw -and (Test-Path 'C:\msys64\mingw64\bin\gcc.exe')){$mingw='C:\msys64\mingw64\bin'}
if(-not $mingw){$g=Get-Command gcc -ErrorAction SilentlyContinue; if($g){$mingw=Split-Path -Parent $g.Source}}
if($mingw){$env:PATH=$mingw+';'+$env:PATH}
$flags=@('-O3','-flto','-march=native','-mtune=native','-std=c11','-Irunner/include','-Irecompiler/include','-Iexternal/sh2-recomp-core/common')
$sdlLink=@('-lmingw32','-lSDL2main','-lSDL2')
$vkLink=@('-lvulkan-1')
$localSdl='out/deps/sdl2/SDL2-2.32.4/x86_64-w64-mingw32'
if(Test-Path "$localSdl/include/SDL2/SDL.h"){
    $flags+=@("-I$localSdl/include","-L$localSdl/lib")
}
$localVk='out/deps/vk/Vulkan-Headers-1.3.296/include'
if(Test-Path "$localVk/vulkan/vulkan.h"){
    $flags+="-I$localVk"
    if(Test-Path 'C:\Windows\System32\vulkan-1.dll'){
        $vkLink=@('C:\Windows\System32\vulkan-1.dll')
    }
}
New-Item -ItemType Directory -Force -Path $ObjectDir,$ProfileDir,(Split-Path -Parent $Output),(Split-Path -Parent $BootOutput) | Out-Null
$profileAbs=(Resolve-Path $ProfileDir).Path.Replace('\','/')
if($Profile -eq 'use' -and -not (Get-ChildItem $ProfileDir -Recurse -Filter '*.gcda')){throw 'No gameplay profile found; generate, run a game, then use.'}
$coreProfile=@()
if($Profile -ne 'off'){$coreProfile+="-fprofile-$Profile=$profileAbs"}
if($Profile -eq 'use'){$coreProfile+=@('-fprofile-correction','-Werror=missing-profile')}
$profiledCores=@('sh2_interp','m68k','scsp','scsp_dsp')
$sources=@('bus','scu_dsp','sh2_interp','sh2_aot','bios','cdblock','vdp1','debugview','vdp2','m68k','m68k_bus','scsp','scsp_dsp','sound','png','smpc','savestate','boot','window','vulkan_renderer','runtime_settings','game_overlay','game_overlay_vk') | ForEach-Object {"runner/src/$_.c"}
$sources+=@('recompiler/src/disc.c','recompiler/src/game_config.c','external/sh2-recomp-core/common/sh2_decoder.c')
$aotObjects=@()
if($AotManifest -and (Test-Path $AotManifest)){
    $aotObjDir="$ObjectDir/aot"
    New-Item -ItemType Directory -Force -Path $aotObjDir | Out-Null
    $aotFlags=@($AotOpt,'-march=native','-mtune=native','-std=c11','-Irunner/include','-Irecompiler/include','-Iexternal/sh2-recomp-core/common')
    $aotFiles=@(Get-Content $AotManifest | Where-Object { $_ -and $_.Trim() -ne '' })
    $hdrTime=(Get-Item 'runner/include/sh2_aot.h').LastWriteTimeUtc
    $satTime=(Get-Item 'runner/include/saturn.h').LastWriteTimeUtc
    if($satTime -gt $hdrTime){$hdrTime=$satTime}
    $jobs=@()
    $builtCount=0
    function Wait-AotJob($job){
        $job.Proc.WaitForExit()
        $rc=$job.Proc.ExitCode
        if($rc -ne 0){
            $errText=''
            if(Test-Path $job.Err){$errText=(Get-Content $job.Err -Raw)}
            throw "AOT compile failed (exit $rc): $($job.File)`n$errText"
        }
        if(Test-Path $job.Err){Remove-Item $job.Err -Force -ErrorAction SilentlyContinue}
    }
    foreach($af in $aotFiles){
        $an=[IO.Path]::GetFileNameWithoutExtension($af)
        $ao="$aotObjDir/$an.o"
        $aotObjects+=$ao
        if((Test-Path $ao) -and ((Get-Item $ao).LastWriteTimeUtc -ge (Get-Item $af).LastWriteTimeUtc) -and ((Get-Item $ao).LastWriteTimeUtc -ge $hdrTime)){
            continue
        }
        $errFile="$aotObjDir/$an.err"
        $p=Start-Process -FilePath 'gcc' -ArgumentList ($aotFlags + @('-c', $af, '-o', $ao)) -NoNewWindow -RedirectStandardError $errFile -PassThru
        $null=$p.Handle
        $jobs+=[PSCustomObject]@{Proc=$p; File=$af; Err=$errFile}
        $builtCount++
        if($jobs.Count -ge $AotJobs){
            Wait-AotJob $jobs[0]
            $jobs=@($jobs | Select-Object -Skip 1)
        }
    }
    foreach($j in $jobs){
        Wait-AotJob $j
    }
    Write-Output "AOT objects ready: $($aotObjects.Count) total ($builtCount compiled at $AotOpt)"
}
$objects=@()
foreach($source in $sources){
    $name=[IO.Path]::GetFileNameWithoutExtension($source)
    $object="$ObjectDir/$name.o"
    $extra=@()
    if($name -in $profiledCores){$extra=$coreProfile}
    & gcc @flags @extra -c $source -o $object
    if($LASTEXITCODE){throw "compile failed: $source"}
    $objects+=$object
}
$link=@()
if($Profile -eq 'generate'){$link+='-lgcov'}
$windowObjects=@($objects | Where-Object { [IO.Path]::GetFileName($_) -ne 'boot.o' }) + $aotObjects
$bootObjects=@($objects | Where-Object { [IO.Path]::GetFileName($_) -notin @('window.o','vulkan_renderer.o','game_overlay.o','game_overlay_vk.o') }) + $aotObjects
& gcc @flags '-Wl,--stack,67108864' @bootObjects @link -o $BootOutput
if($LASTEXITCODE){throw 'boot runtime link failed'}
& gcc @flags '-Wl,--stack,67108864' @windowObjects @link @sdlLink @vkLink -o $Output
if($LASTEXITCODE){throw 'runtime link failed'}
Write-Output "Built $BootOutput and $Output (CPU/audio profile: $Profile)"
exit 0
