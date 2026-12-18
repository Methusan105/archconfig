@echo off
rem Starts GameInstaller.ps1 under PowerShell 7. Double-clicking a .ps1 hands it to
rem Windows PowerShell 5.1, whose runtime is where the odd conversion errors come from.
setlocal
set "SCRIPT=%~dp0GameInstaller.ps1"

where pwsh >nul 2>&1
if errorlevel 1 (
  if exist "%ProgramFiles%\PowerShell\7\pwsh.exe" (
    set "PWSH=%ProgramFiles%\PowerShell\7\pwsh.exe"
  ) else (
    echo.
    echo   PowerShell 7 is not installed.
    echo   Install it once with:  winget install --id Microsoft.PowerShell
    echo.
    pause
    exit /b 1
  )
) else (
  set "PWSH=pwsh"
)

"%PWSH%" -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" %*
set "CODE=%ERRORLEVEL%"
if not "%CODE%"=="0" (
  echo.
  echo   exited with %CODE%
  pause
)
exit /b %CODE%
