REM SPDX-License-Identifier: AGPL-3.0-or-later
@echo off
REM scripts\dev\run-live-server.bat -- start the LIVE kaarne server (HTTP mode: /api/* and the web\ dashboard) against this
REM checkout's real database, then open the dashboard in the browser or the desktop app. It is run by hand.
REM
REM   scripts\dev\run-live-server.bat               start (or reuse) the server, then ask: (B)rowser or (D)esktop, (L)eave or (S)top
REM   scripts\dev\run-live-server.bat --start-only  start (or reuse) the server and exit without prompting (scripts\dev\deploy-build.bat)
REM   scripts\dev\run-live-server.bat --print       resolve and print every setting, path and command line; run nothing; exit 0
REM
REM Exit codes: 0 = the server is up (or was reused), or --print; 1 = the binary is not deployed, or the server did
REM not come up.
REM
REM The server runs DETACHED: `--detach` gives it no window of its own, so closing this window
REM never stops it (a console CTRL_CLOSE would otherwise take the whole fleet down). Stop it explicitly:
REM answer S below, or run `build\kaarne.exe --stop --port 8779`; --stop waits for the daemon's shutdown-complete line.
REM
REM Prerequisite: build\kaarne.exe is DEPLOYED: build in CLion or with
REM `kaarne-build.bat build kaarne` (the central tree under the build
REM root), then run scripts\dev\deploy-build.bat. The desktop
REM app is optional: `kaarne-build.bat desktop` puts it in ONE place, <build root>\desktop\kaarne-desktop.exe, stamped
REM with its git sha; this script never launches desktop\src-tauri\target\debug.
REM
REM No path of the checkout is written here: everything hangs off this script's own folder (%~dp0, two levels below the repository root), so the script works
REM unchanged from any checkout folder. Every variable it sets is KAARNE_X; what it reads (home, build root, desktop
REM app) it reads as KAARNE_X only, like the binary does.

setlocal

REM ==================================================================================================================
REM SETTINGS -- every value a person may want to change. Nothing below this block sets a setting.
REM Every variable of the script itself starts with RLS_; :run_clean clears them all before it starts the daemon, the
REM desktop app or --stop, so a child receives only the KAARNE_* values below (no stop command line
REM and no generic name may reach the daemon and, through it, the agent sessions).
REM ==================================================================================================================
REM The port lives in KAARNE_HTTP_PORT only -- never a plain PORT. A plain PORT would go
REM into the daemon's environment and from there into every agent session, where a scratch script's PORT=${PORT:-...}
REM could aim a `--stop` at this production daemon.
set "KAARNE_HTTP_PORT=8779"
REM Address the daemon binds: 0.0.0.0 = every interface (LAN/tunnel reach is limited by KAARNE_LAN_SCOPE + the firewall).
set "KAARNE_HTTP_BIND=0.0.0.0"
REM Which non-local clients the daemon admits (wildcard bind + mobile).
set "KAARNE_LAN_SCOPE=mobile"
REM Host the browser and the desktop app use to reach the server.
set "RLS_URL_HOST=127.0.0.1"
REM Folder under this checkout holding the deployed binary, and its name.
set "RLS_BIN_DIR=build"
set "RLS_BIN_NEW=kaarne.exe"
REM Folder under this checkout served as the dashboard (KAARNE_WEB_ROOT).
set "RLS_WEB_DIR=web"
REM The desktop app inside the build root: <build root>\desktop\kaarne-desktop.exe.
set "RLS_DESKTOP_REL=desktop\kaarne-desktop.exe"
REM Brand folder (home and checkout) and the files read from it.
set "RLS_BRAND_NEW=.kaarne"
set "RLS_DB_NEW=kaarne.db"
set "RLS_CONFIG_NAME=config.json"
REM The build root when neither KAARNE_BUILD_ROOT nor config.json names one: <home>\build.
set "RLS_BUILD_ROOT_DEFAULT_REL=build"
REM ==================================================================================================================

REM ---- main: the stages in order ----
set "RLS_MODE=run"
if /i "%~1"=="--start-only" set "RLS_MODE=start-only"
if /i "%~1"=="--print" set "RLS_MODE=print"
call :stage1_resolve_paths
if "%RLS_MODE%"=="print" goto :print_plan
call :stage2_check_binary || exit /b 1
call :stage3_start_or_reuse || exit /b 1
if "%RLS_MODE%"=="start-only" exit /b 0
call :stage4_show_stop_and_token
call :stage5_open_dashboard
call :stage6_leave_or_stop
endlocal
exit /b 0

REM ==================================================================================================================
REM STAGES
REM ==================================================================================================================

REM ---- Stage 1: resolve paths. Leaves set: RLS_HERE (this script's folder), RLS_ROOT (the repository root, two levels up), RLS_EXE, RLS_EXE_NAME, KAARNE_PROJECT_ROOT, KAARNE_WEB_ROOT, RLS_PROJECT_DB, RLS_HOME_DIR,
REM      RLS_BUILD_ROOT (only when no DESKTOP_EXE variable is set), RLS_DESKTOP_EXE, RLS_URL_BASE, RLS_STOP_CMD, RLS_TOKEN_CMD. Starts nothing.
:stage1_resolve_paths
set "RLS_HERE=%~dp0"
REM The repository root is two levels above this folder (scripts\dev\); every path below that lives in the checkout is built from it, with the trailing backslash kept.
for %%I in ("%RLS_HERE%..\..") do set "RLS_ROOT=%%~fI\"
set "RLS_EXE=%RLS_ROOT%%RLS_BIN_DIR%\%RLS_BIN_NEW%"
for %%E in ("%RLS_EXE%") do set "RLS_EXE_NAME=%%~nxE"
REM KAARNE_PROJECT_ROOT pins the database to this checkout, whatever working directory `start` resolves to.
set "KAARNE_PROJECT_ROOT=%RLS_ROOT%"
set "KAARNE_WEB_ROOT=%RLS_ROOT%%RLS_WEB_DIR%"
set "RLS_PROJECT_DB=%RLS_ROOT%%RLS_BRAND_NEW%\%RLS_DB_NEW%"
set "RLS_HOME_DIR=%KAARNE_HOME%"
if defined RLS_HOME_DIR goto :home_from_env
set "RLS_HOME_DIR=%USERPROFILE%\%RLS_BRAND_NEW%"
goto :home_done
:home_from_env
if "%RLS_HOME_DIR:~-1%"=="\" set "RLS_HOME_DIR=%RLS_HOME_DIR:~0,-1%"
:home_done
set "RLS_DESKTOP_EXE=%KAARNE_DESKTOP_EXE%"
set "RLS_DESKTOP_HOW=build root"
if defined RLS_DESKTOP_EXE set "RLS_DESKTOP_HOW=variable"
if defined RLS_DESKTOP_EXE goto :desktop_done
call :resolve_build_root
set "RLS_DESKTOP_EXE=%RLS_BUILD_ROOT%\%RLS_DESKTOP_REL%"
:desktop_done
set "RLS_URL_BASE=http://%RLS_URL_HOST%:%KAARNE_HTTP_PORT%"
set RLS_STOP_CMD="%RLS_EXE%" --stop --port %KAARNE_HTTP_PORT%
REM The carets survive this set, so every echo of RLS_TOKEN_CMD prints <your-slug> literally.
set RLS_TOKEN_CMD="%RLS_EXE%" --add-principal ^^^<your-slug^^^> --admin
goto :eof

REM ---- Stage 2: check the binary is deployed; otherwise say how to deploy it and fail (exit 1). Leaves nothing set.
:stage2_check_binary
if exist "%RLS_EXE%" exit /b 0
echo build\kaarne.exe isn't deployed yet. Build in CLion ^(or kaarne-build.bat build kaarne^),
echo then run scripts\dev\deploy-build.bat to copy it into build\.
pause
exit /b 1

REM ---- Stage 3: reuse a server already listening on the port, else start one detached; fail (exit 1) when it does
REM      not come up. --detach waits (up to 120 s) until the daemon answers /api/status, prints its pid and exits 0; on
REM      failure it prints the daemon's log tail and exits non-zero (3 = a daemon is already running on this port).
:stage3_start_or_reuse
call :port_listening
if "%RLS_LISTENING%"=="0" goto :start_daemon
echo A server is already listening on :%KAARNE_HTTP_PORT% -- reusing it instead of
echo launching a second %RLS_EXE_NAME%.
exit /b 0
:start_daemon
echo Starting the live kaarne server on :%KAARNE_HTTP_PORT% against %RLS_PROJECT_DB% ...
call :run_clean "%RLS_EXE%" --detach
set "RLS_DETACH_RC=%errorlevel%"
if "%RLS_DETACH_RC%"=="0" exit /b 0
if not "%RLS_DETACH_RC%"=="3" goto :start_failed
echo A kaarne daemon is already running on :%KAARNE_HTTP_PORT% -- reusing it.
exit /b 0
:start_failed
echo Aborting -- the live server did not come up on :%KAARNE_HTTP_PORT% ^(see the lines above^).
if not "%RLS_MODE%"=="start-only" pause
exit /b 1

REM ---- Stage 4: show how to stop the server and how to mint a token. Leaves nothing set.
:stage4_show_stop_and_token
echo.
echo Live server running, detached: closing this window leaves it up.
echo Stop it with:  %RLS_STOP_CMD%
echo Every --stop is dated in %RLS_HOME_DIR%\daemon-control.log
echo If you don't have a token yet, mint one:
echo   %RLS_TOKEN_CMD%
echo.
goto :eof

REM ---- Stage 5: open the dashboard in the browser, or in the desktop app (falls back to the browser when the app is
REM      not built). Leaves KAARNE_URL set when the desktop app runs.
:stage5_open_dashboard
choice /C BD /M "Open the dashboard in (B)rowser or (D)esktop app"
if errorlevel 2 goto :open_desktop
goto :open_browser
:open_desktop
if exist "%RLS_DESKTOP_EXE%" goto :desktop_present
echo Desktop shell isn't built yet: %RLS_DESKTOP_EXE% does not exist.
echo Build it with:  kaarne-build.bat desktop
echo ^(or the build tool: build action=build targets=["desktop"]^). No other copy is launched.
echo Falling back to the browser instead.
goto :open_browser
:desktop_present
set "KAARNE_URL=%RLS_URL_BASE%"
echo Desktop shell: %RLS_DESKTOP_EXE%
for %%D in ("%RLS_DESKTOP_EXE%") do if exist "%%~dpnD.stamp.txt" findstr /B "sha= worktree=" "%%~dpnD.stamp.txt"
echo Launching kaarne desktop against the live server...
call :run_clean "%RLS_DESKTOP_EXE%"
echo Desktop app closed.
goto :eof
:open_browser
start "" "%RLS_URL_BASE%/"
goto :eof

REM ---- Stage 6: leave the server up (the default) or stop it. Closing this window instead of answering also leaves it
REM      up; offered even when the server was already running before this script. Leaves nothing set.
:stage6_leave_or_stop
choice /C LS /M "(L)eave the live server running, or (S)top it now"
if errorlevel 2 goto :stop_server
echo Leaving the server up. Stop it later with: %RLS_STOP_CMD%
echo ^(every --stop is dated in daemon-control.log beside daemon-process.json^)
goto :eof
:stop_server
echo Stopping the live server ^(waits for its shutdown-complete line^)...
call :run_clean %RLS_STOP_CMD%
goto :eof

REM ---- --print: every setting, resolved path and command line, without starting, stopping or opening anything.
:print_plan
echo %~nx0 --print  (nothing is started, stopped or opened)
echo.
echo [settings]
echo   KAARNE_HTTP_PORT=%KAARNE_HTTP_PORT%
echo   KAARNE_HTTP_BIND=%KAARNE_HTTP_BIND%
echo   KAARNE_LAN_SCOPE=%KAARNE_LAN_SCOPE%
echo   RLS_URL_HOST=%RLS_URL_HOST%
echo   RLS_BIN_DIR=%RLS_BIN_DIR%  RLS_BIN_NEW=%RLS_BIN_NEW%  RLS_WEB_DIR=%RLS_WEB_DIR%  RLS_DESKTOP_REL=%RLS_DESKTOP_REL%
echo   RLS_BRAND_NEW=%RLS_BRAND_NEW%  RLS_DB_NEW=%RLS_DB_NEW%
echo   RLS_CONFIG_NAME=%RLS_CONFIG_NAME%  RLS_BUILD_ROOT_DEFAULT_REL=%RLS_BUILD_ROOT_DEFAULT_REL%
echo.
echo [resolved paths]
echo   script folder      %RLS_HERE%
set "RLS_EXE_STATE=deployed"
if not exist "%RLS_EXE%" set "RLS_EXE_STATE=MISSING: a real run exits 1 here"
echo   binary             %RLS_EXE%  (%RLS_EXE_STATE%)
echo   project database   %RLS_PROJECT_DB%
echo   home folder        %RLS_HOME_DIR%
set "RLS_ROOT_SHOWN=%RLS_BUILD_ROOT%"
if "%RLS_DESKTOP_HOW%"=="variable" set "RLS_ROOT_SHOWN=not resolved: KAARNE_DESKTOP_EXE is set"
echo   build root         %RLS_ROOT_SHOWN%
set "RLS_DESKTOP_STATE=present"
if not exist "%RLS_DESKTOP_EXE%" set "RLS_DESKTOP_STATE=missing: the desktop choice falls back to the browser"
echo   desktop app        %RLS_DESKTOP_EXE%  (%RLS_DESKTOP_STATE%)
echo   control log        %RLS_HOME_DIR%\daemon-control.log
echo.
echo [environment the daemon and the desktop app receive from this script]
echo   KAARNE_HTTP_PORT=%KAARNE_HTTP_PORT%
echo   KAARNE_HTTP_BIND=%KAARNE_HTTP_BIND%
echo   KAARNE_LAN_SCOPE=%KAARNE_LAN_SCOPE%
echo   KAARNE_PROJECT_ROOT=%KAARNE_PROJECT_ROOT%
echo   KAARNE_WEB_ROOT=%KAARNE_WEB_ROOT%
echo   KAARNE_URL=%RLS_URL_BASE%  (desktop app only)
echo.
echo [command lines]
call :port_listening
set RLS_START_SHOWN="%RLS_EXE%" --detach
if "%RLS_LISTENING%"=="1" set "RLS_START_SHOWN=none: a server already listens on :%KAARNE_HTTP_PORT%, it is reused"
echo   start:    %RLS_START_SHOWN%
echo   stop:     %RLS_STOP_CMD%
echo   token:    %RLS_TOKEN_CMD%
echo   browser:  start "" "%RLS_URL_BASE%/"
echo   desktop:  "%RLS_DESKTOP_EXE%"
endlocal
exit /b 0

REM ==================================================================================================================
REM HELPERS
REM ==================================================================================================================

REM call :run_clean <command line> -- runs it with every RLS_ variable cleared (the arguments are expanded before the
REM clearing); returns the command's exit code. The KAARNE_* values stay.
:run_clean
setlocal
for /f "delims==" %%V in ('set RLS_ 2^>nul') do set "%%V="
%*
endlocal & exit /b %errorlevel%

REM RLS_LISTENING=1 when something listens on KAARNE_HTTP_PORT, else 0.
:port_listening
set "RLS_LISTENING=0"
netstat -ano | findstr :%KAARNE_HTTP_PORT% | findstr LISTENING >nul 2>&1
if not errorlevel 1 set "RLS_LISTENING=1"
goto :eof

REM RLS_BUILD_ROOT = KAARNE_BUILD_ROOT, else "build_root" of <home>\config.json, else <home>\build.
:resolve_build_root
set "RLS_BUILD_ROOT=%KAARNE_BUILD_ROOT%"
if defined RLS_BUILD_ROOT goto :eof
set "RLS_CFG=%RLS_HOME_DIR%\%RLS_CONFIG_NAME%"
set "RLS_BUILD_ROOT_RAW="
if exist "%RLS_CFG%" for /f "tokens=1* delims=:" %%A in ('findstr /C:"\"build_root\"" "%RLS_CFG%"') do set "RLS_BUILD_ROOT_RAW=%%B"
if not defined RLS_BUILD_ROOT_RAW goto :root_default
set "RLS_BUILD_ROOT_RAW=%RLS_BUILD_ROOT_RAW:\\=\%"
set "RLS_BUILD_ROOT_RAW=%RLS_BUILD_ROOT_RAW:"=%"
set "RLS_BUILD_ROOT_RAW=%RLS_BUILD_ROOT_RAW:,=%"
for /f "tokens=*" %%T in ("%RLS_BUILD_ROOT_RAW%") do set "RLS_BUILD_ROOT=%%T"
if defined RLS_BUILD_ROOT goto :eof
:root_default
set "RLS_BUILD_ROOT=%RLS_HOME_DIR%\%RLS_BUILD_ROOT_DEFAULT_REL%"
goto :eof
