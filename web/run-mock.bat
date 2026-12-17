REM SPDX-License-Identifier: AGPL-3.0-or-later
@echo off
REM One-click mock preview: no backend, no build, no npm, nothing to
REM understand -- just double-click. Exists because ES modules don't load
REM over file:// (api.js's own note), so *some* static file server is
REM unavoidable as long as this stays buildless -- this hides that from
REM anyone who just wants to look at a screen (designers included).
REM Same polling pattern as desktop\run-against-mock.bat, just opening a
REM plain browser tab instead of the Tauri shell.

setlocal
set "HERE=%~dp0"
set "PORT=8780"

echo Starting the Kaarne mock preview on :%PORT% ...
start "Kaarne mock server" /min cmd /c "cd /d "%HERE%" && python -m http.server %PORT%"

powershell -NoProfile -Command ^
  "$ok=$false; for($i=0;$i -lt 40;$i++){ try { (New-Object Net.Sockets.TcpClient).Connect('127.0.0.1',%PORT%); $ok=$true; break } catch { Start-Sleep -Milliseconds 250 } };" ^
  "if(-not $ok){ Write-Host 'Preview server never came up on :%PORT%.'; exit 1 }"
if errorlevel 1 (
  echo Aborting — is something else already using :%PORT%?
  pause
  exit /b 1
)

start "" "http://localhost:%PORT%/"
echo.
echo Preview is running in the background. Press any key in this window when you're done to stop it.
pause >nul
echo Shutting down the preview server...
for /f "tokens=5" %%p in ('netstat -ano ^| findstr :%PORT% ^| findstr LISTENING') do taskkill /PID %%p /F >nul 2>&1

endlocal
