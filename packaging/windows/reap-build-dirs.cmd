REM SPDX-License-Identifier: AGPL-3.0-or-later
@echo off
setlocal EnableExtensions

rem ---------------------------------------------------------------------
rem Owner-run, double-clickable wrapper around reap-build-dirs.ps1
rem (task BUILD-DIR-REAP, doc 70 S3). This is the "ready-to-click"
rem version of the two-step dance in the README: it always dry-runs
rem first, always shows the full candidate list before asking anything,
rem and only ever runs for real after the exact typed word YES. It takes
rem no parameters of its own -- the .ps1's defaults (real roots, real
rem keep-list) are what it always uses.
rem ---------------------------------------------------------------------

cd /d "%~dp0"

echo ============================================================
echo  Kaarne - Reap central build dirs (packaging\windows)
echo ============================================================
echo.

rem --- Refuse to proceed if a gate or build looks to be running. This
rem     script never kills anything -- it only looks, and stops if it
rem     sees a process name that could be a live gate/build. ---
set "BUSY="
for %%P in (kaarne_tests.exe cl.exe ninja.exe link.exe) do (
    "%SystemRoot%\System32\tasklist.exe" /FI "IMAGENAME eq %%P" 2>NUL | "%SystemRoot%\System32\find.exe" /I "%%P" >NUL
    if not errorlevel 1 (
        echo [ABORT] %%P is currently running -- a gate or build looks to be in progress.
        set "BUSY=1"
    )
)
if defined BUSY (
    echo.
    echo Wait for the build/gate to finish, then re-run this script.
    echo Nothing was touched. Nothing was deleted.
    echo.
    pause
    exit /b 1
)

echo No build/gate processes detected (kaarne_tests.exe, cl.exe, ninja.exe, link.exe).
echo.

rem --- Timestamped log file, beside this .cmd. Locale-independent, via
rem     PowerShell's own Get-Date, rather than parsing %date%/%time%. ---
set "TS="
for /f "usebackq delims=" %%i in (`powershell -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss"`) do set "TS=%%i"
if not defined TS (
    echo [ABORT] Could not determine a timestamp for the log file.
    echo Nothing was touched. Nothing was deleted.
    echo.
    pause
    exit /b 1
)
set "LOGFILE=reap-build-dirs.%TS%.log"

echo Step 1 of 2: DRY RUN (-WhatIf) -- this lists candidates and deletes
echo nothing. Console output is also saved to:
echo   %LOGFILE%
echo.

powershell -NoProfile -ExecutionPolicy Bypass -Command "& '.\reap-build-dirs.ps1' -WhatIf *>&1 | Tee-Object -FilePath '%LOGFILE%'"
if errorlevel 1 (
    echo.
    echo [ABORT] The dry run reported an error -- see %LOGFILE%.
    echo Nothing was deleted.
    echo.
    pause
    exit /b 1
)

echo.
echo ============================================================
echo  Review the candidate list, total GB, and SKIPPED count above
echo  (also saved in %LOGFILE%) before continuing.
echo ============================================================
echo.

set "ANSWER="
set /p ANSWER=Type exactly YES (uppercase) to delete the candidates listed above -- anything else aborts:
if not "%ANSWER%"=="YES" (
    echo.
    echo Aborted -- input was not exactly YES. Nothing was deleted.
    echo.
    pause
    exit /b 0
)

echo.
echo Step 2 of 2: REAL RUN -- deleting the candidates listed above.
echo Your typed YES above replaces PowerShell's own per-batch confirmation
echo prompt (-Confirm:$false); everything else about the run is identical
echo to the dry run. Appending to the same log:
echo   %LOGFILE%
echo.

powershell -NoProfile -ExecutionPolicy Bypass -Command "& '.\reap-build-dirs.ps1' -Execute -Confirm:$false *>&1 | Tee-Object -FilePath '%LOGFILE%' -Append"
if errorlevel 1 (
    echo.
    echo [ERROR] The real run reported an error -- see %LOGFILE% for details.
    echo.
    pause
    exit /b 1
)

echo.
echo Done. Free space before/after is printed above and saved in %LOGFILE%.
echo.
pause
exit /b 0
