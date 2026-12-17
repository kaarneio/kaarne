# SPDX-License-Identifier: AGPL-3.0-or-later
# Lists every currently running kaarne.exe process -- that one program is the whole list, no other image
# name is in it -- as one "PID|ExecutablePath" line per process (ExecutablePath blank if CIM couldn't resolve it).
#
# Used by scripts/dev/deploy-build.bat's :kill_scoped_kaarne step
# to confirm each PID's own executable path BEFORE killing it,
# instead of a blanket `taskkill /f /im <exe name>` -- that matches every
# process of that name on the whole machine, not just the one(s) this
# deploy targets (a name-based taskkill can kill unrelated server processes
# at once, including the live production dashboard, with no crash trace anywhere).
#
# Kept as its own .ps1 file rather than an inline `powershell -Command`
# one-liner in the .bat: the filter/pipe/string-interpolation mix below
# needs nested double quotes that are miserable and fragile to get right
# once they're re-escaped through cmd.exe's own quote-toggling on a single
# command line. A real .ps1 file needs only PowerShell's own quoting rules, none of cmd's.
Get-CimInstance Win32_Process -Filter "Name='kaarne.exe'" |
    ForEach-Object { "$($_.ProcessId)|$($_.ExecutablePath)" }
