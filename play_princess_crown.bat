@echo off
setlocal
cd /d "%~dp0"
if exist "runner\PrincessCrownRecomp_opt.exe" move /y "runner\PrincessCrownRecomp_opt.exe" "runner\PrincessCrownRecomp.exe" >nul 2>&1
if not exist "games\princess_crown\smpc.bin" set SATURN_SMEM=00,00,00,01
"runner\PrincessCrownRecomp.exe" "games\princess_crown\game.toml" %*
if errorlevel 1 (
    echo.
    echo Launch failed with exit code %ERRORLEVEL%.
    echo Check the "disc =" path in games\princess_crown\game.toml.
    pause
)
