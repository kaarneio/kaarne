#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Detached-daemon job measurement: builds scripts/detach-job-harness.cpp with the MSVC toolchain and runs it
# against a built kaarne.exe on a SCRATCH home and a literal non-production port. See the .cpp header for the protocol.
#
#   scripts/detach-job-harness.sh <path-to-kaarne.exe> [scratch-root] [--breakaway-ok] [--no-relay] [--keep]
#
# The scratch root without an argument is <build root>/t/detach-job (KAARNE_BUILD_ROOT).
# Run it from a SHORT foreground call (not a background tool job). Windows only. Never touches :8779 or any checkout's .kaarne.
set -e
DAEMON_EXE="$1"
BUILD_ROOT="${KAARNE_BUILD_ROOT-}"
SCRATCH="${2:-${BUILD_ROOT:+$BUILD_ROOT/t/detach-job}}"
if [ "$#" -ge 2 ]; then shift 2; else shift "$#"; fi
[ -n "$DAEMON_EXE" ] && [ -f "$DAEMON_EXE" ] && [ -n "$SCRATCH" ] || { echo "usage: $0 <kaarne.exe> <scratch-root> [--breakaway-ok] [--no-relay] [--keep]" >&2; exit 2; }
PORT=38641
export KAARNE_HTTP_PORT="$PORT"
[ -n "$PORT" ] && [ "$PORT" != 8779 ] && [ "$PORT" = "$KAARNE_HTTP_PORT" ] || exit 1
HERE="$(cd "$(dirname "$0")" && pwd)"
HOME_DIR="$SCRATCH/home-$$"
mkdir -p "$HOME_DIR" "$SCRATCH/bin"
WIN_SRC="$(cygpath -w "$HERE/detach-job-harness.cpp")"
WIN_BIN="$(cygpath -w "$SCRATCH/bin")"
VCVARS="C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\VC\\Auxiliary\\Build\\vcvars64.bat"
BAT="$SCRATCH/bin/build-harness.bat"
printf '@echo off\r\ncall "%s" >nul\r\ncl /nologo /EHsc /O2 /std:c++20 "%s" /Fe:"%s\\detach-job-harness.exe" /Fo:"%s\\detach-job-harness.obj" ws2_32.lib\r\n' \
    "$VCVARS" "$WIN_SRC" "$WIN_BIN" "$WIN_BIN" > "$BAT"
cmd //c "$(cygpath -w "$BAT")" >&2
"$SCRATCH/bin/detach-job-harness.exe" "$DAEMON_EXE" "$(cygpath -w "$HOME_DIR")" "$PORT" "$@"
