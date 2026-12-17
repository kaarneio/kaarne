REM SPDX-License-Identifier: AGPL-3.0-or-later
@echo off
REM One-click launcher: starts web/'s mock static file server, points the
REM built desktop shell (kaarne-desktop.exe) at it via KAARNE_URL, and tears
REM the mock server back down when the window closes. Exists so testing the
REM desktop shell against ./mock/*.json doesn't require opening a shell and
REM typing the two-command dance by hand every time.
REM
REM Prerequisite: the shell must already be built once —
REM   cd desktop\src-tauri ^&^& cargo build

setlocal
set "HERE=%~dp0"
set "WEB=%HERE%..\web"
set "EXE=%HERE%src-tauri\target\debug\kaarne-desktop.exe"
set "PORT=8780"

if not exist "%EXE%" (
  echo Desktop shell isn't built yet. Run this once first:
  echo   cd desktop\src-tauri ^&^& cargo build
  pause
  exit /b 1
)

echo Starting the mock file server on :%PORT% ...
start "Kaarne mock server" /min cmd /c "cd /d "%WEB%" && python -m http.server %PORT%"

powershell -NoProfile -Command ^
  "$ok=$false; for($i=0;$i -lt 40;$i++){ try { (New-Object Net.Sockets.TcpClient).Connect('127.0.0.1',%PORT%); $ok=$true; break } catch { Start-Sleep -Milliseconds 250 } };" ^
  "if(-not $ok){ Write-Host 'Mock server never came up on :%PORT%.'; exit 1 }"
if errorlevel 1 (
  echo Aborting — the mock server didn't start. Is another process already on :%PORT%?
  pause
  exit /b 1
)

set "KAARNE_URL=http://127.0.0.1:%PORT%"
echo Launching Kaarne desktop against the mock dashboard...
"%EXE%"

echo Shutting down the mock server...
for /f "tokens=5" %%p in ('netstat -ano ^| findstr :%PORT% ^| findstr LISTENING') do taskkill /PID %%p /F >nul 2>&1

endlocal
