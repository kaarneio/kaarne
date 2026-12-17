#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-guard-kill.sh -- PreToolUse kill guard.
#
# WHY: force-killing WindowsTerminal.exe -- the one process hosting
# every console window of a user, "identified" by a window title -- takes
# the desktop shell down with it;
# `taskkill /IM` on the daemon image name kills a production daemon and a
# tree kill can take a user's Firefox. The full policy and
# parser live in kaarne-guard-kill.py next to this file -- ONE source of
# truth shared with kaarne-guard-kill.ps1, so the two can never drift.
#
# THIS WRAPPER:
#   1. prefilter -- no kill-ish word anywhere in the hook input (and no
#      removal verb together with a gate-lock-ish word or a directory the
#      daemon's own sources of the gate-lock path name -- the
#      analyzer also denies rm/mv of the machine-wide gate-lock directory) ->
#      allow at once, without starting python (this runs before EVERY Bash
#      call);
#   2. resolves every number in the input that is a live MSYS pid to its
#      Windows pid (/proc/<n>/winpid) -- Git Bash's `kill` takes MSYS pids,
#      the analyzer checks Windows images -- and hands the map to python;
#   3. runs the analyzer: exit 2 (deny, reason on stderr) or 0 (allow);
#   4. if the analyzer cannot run at all (no python, no analyzer file, no
#      scratch directory for the pid map, a crash): DENIES every input that
#      got past the prefilter -- without the analyzer the target's owner
#      cannot be verified.
#   ADVICE: an input
#   with no kill-ish and no gate-removal word but a `timeout ` command word
#   also runs the analyzer, which may print a PreToolUse additionalContext
#   (advice: bound a native program with its own time limit) on stdout and
#   exit 0. Such an input is ADVISORY_ONLY: if the analyzer or anything
#   around it cannot run, it is ALLOWED -- advice is not a safety gate.
#   The same routing, and the same ADVISORY_ONLY
#   fail-open, for an input with `node` and `--test` in an AGENT session
#   (KAARNE_AGENT_SESSION_ID set): the analyzer refuses an unbounded hand-run
#   `node --test` (exit 2, a message naming `build action=webtest`).
#   OWN-ORPHAN PROOF: a kill of a tool this session's own Bash
#   call left behind with a dead parent chain is judged in the analyzer too.
#
# FAILS CLOSED:
# Claude Code treats ANY non-2 exit as an allow, so the EXIT trap below
# turns every exit that is not a deliberate allow()/deny() (a set -e/-u
# abort, a signal, a missing tool) into exit 2 with a "guard could not run:
# ..." denial message. The prefilter is a bash
# builtin match, not `printf | grep` (a missing grep would make `! grep`
# true and allow EVERYTHING, as in a daemon-run job whose bash
# has no Git `usr\bin` on PATH). The pid-map scratch directory is retried
# once after 200 ms, then tried under $RUNNER_TEMP, $TMPDIR, $TEMP, $TMP
# and /tmp, and only then denied (without the map, `kill <MSYS pid>` of a
# protected process would reach the analyzer as an unknown number -- an
# allow).
#
# INSTALLATION: a PreToolUse group (matcher "^(Bash|PowerShell)$", type
# "command") in every provisioned worktree's own .claude/settings.local.json
# (Worktree.cpp ensure_worktree_guard_hooks -> KaarneInitHooks.cpp
# write_claude_guard_hooks). NOT in the primary checkout's
# own .claude/settings.json: that file is untracked (user-managed), so
# nothing in this repo ships it -- a human who wants their own shell guarded
# adds the same group there by hand. Unlike kaarne-guard-git.sh there is no
# role exemption: no role may kill what it does not own.
#
# CONTRACT (Claude Code PreToolUse "command" hook): stdin = one JSON object
# with `tool_name` and `tool_input.command`. Exit 2 blocks the call and
# stderr is the reason; exit 0 lets it proceed.
#
# TEST SEAMS (read from THIS process's environment, which is claude.exe's --
# a Bash command cannot set them for its own hook): KAARNE_GUARD_KILL_PYTHON
# (interpreter; a missing path exercises step 4), KAARNE_GUARD_KILL_SESSION_PID
# (see the .py header). KAARNE_ names only; the old
# spelling is read only where it adds protection (the gate-lock sources in
# add_gate_dirs) or makes a session stricter (the
# agent-session test of the bare `node --test` rule).
set -Eeuo pipefail

GUARD_NAME="kaarne-guard-kill"
GUARD_DECIDED=0
GUARD_FAIL_AT=""
WORK_DIR=""
ADVISORY_ONLY=0

guard_on_exit() {
    local rc=$?
    if [ -n "$WORK_DIR" ]; then
        rm -rf "$WORK_DIR" 2>/dev/null || :
    fi
    if [ "$GUARD_DECIDED" != "1" ] && [ "$ADVISORY_ONLY" = "1" ]; then
        exit 0 # routed for advice only: nothing to deny
    fi
    if [ "$GUARD_DECIDED" != "1" ]; then
        printf '%s\n' "${GUARD_NAME}: guard could not run: unexpected failure (exit ${rc}${GUARD_FAIL_AT:+ at ${GUARD_FAIL_AT}}) — command denied; retry or ask the owner" >&2
        exit 2
    fi
}
trap guard_on_exit EXIT
trap 'GUARD_FAIL_AT="line ${LINENO}: ${BASH_COMMAND}"' ERR

allow() {
    GUARD_DECIDED=1
    exit 0
}

# $1 = what could not run; always exit 2.
deny_infra() {
    GUARD_DECIDED=1
    if [ "$ADVISORY_ONLY" = "1" ]; then
        exit 0 # routed for advice only (a `timeout ` command word): advice is not a safety gate
    fi
    printf '%s\n' "${GUARD_NAME}: DENIED [analyzer-unavailable] guard could not run: $1 — command denied; retry or ask the owner. Standing rule: kill ONLY a PID you captured when YOU spawned it; never by image name, window title or filter; never a console host (WindowsTerminal/OpenConsole/conhost), explorer, kaarne-desktop, a browser/IDE, the live kaarne daemon, or a cmd/powershell/claude/kaarne/kaarne_tests you did not spawn. For a worker's OWN stand-in (a process YOU spawned in THIS shell), the documented pattern is \`kill \$!\` / \`kill \$SP\` on the MSYS pid captured at spawn time -- never \`taskkill //PID <shell-variable>\`, which this guard refuses as an unresolved target it cannot verify before it runs. If you cannot prove ownership, leave it running and report the PID. Past cases behind this rule: killing WindowsTerminal.exe took the whole desktop down; taskkill /IM killed 8 daemon processes including production; a tree kill closed a user's Firefox." >&2
    exit 2
}

# Git for Windows' usr/bin/bash.exe started directly by a process whose PATH
# has no Git `usr\bin` finds no coreutils at all; appending never shadows
# anything the caller put first.
PATH="${PATH:+${PATH}:}/usr/bin:/bin"

INPUT=""
if ! INPUT="$(cat)"; then
    deny_infra "could not read the hook input on stdin"
fi

# --stop/--restart/--detach: kaarne.exe daemon control -- the analyzer
# denies it from an agent session unless it carries --port <literal non-production port>.
KILLISH='kill|stop-process|spps|wmic|terminate|remove-ciminstance|remove-wmiobject|rwmi|powershell|pwsh|--stop|--restart|--detach'
# Gate-lock rule: a removal/move verb AND a word that could name the
# machine-wide gate lock (gate, a hidden-name glob, or a configured directory: gate_dir_match) -- both must be present,
# so ordinary commands never start python. The verb's left edge also accepts a JSON-escaped newline/tab/CR (a backslash and n, t or r).
GATEISH='gate|\.[a-z]*[*?[]'
# `timeout` as a command word (not `--test-timeout`, not `timeoutMs`, not the tool input's own
# "timeout": field) -- the analyzer only advises on it.
TIMEOUTISH='(^|[^[:alnum:]_.-])timeout[[:space:]]'
REMOVEISH='(^|[^[:alnum:]_-]|\\[ntr])(rm|rmdir|unlink|rd|del|erase|remove-item|ri|shred|mv|move|move-item|mi|ren|rename|rename-item|rni|find)($|[^[:alnum:]_-])'
INPUT_LOWER="${INPUT,,}"

# --- The directories the daemon's own sources of the gate-lock path name. kaarne-guard-kill.py
# (gate_lock_sources) is the rule; this is the same list, read without starting a process, to decide whether python
# has to look. A candidate too many only costs that look.

# One candidate lock directory per element.
GATE_DIRS=()

# $1 = a home directory: its config.json's gate_lock_dir and build_root.
add_config_gate_dirs() {
    local text="" field='"(gate_lock_dir|build_root)"[[:space:]]*:[[:space:]]*"(([^"\\]|\\.)*)"'
    if [ -r "$1/config.json" ]; then
        IFS= read -r -d '' text 2>/dev/null < "$1/config.json" || :
    fi
    while [[ "$text" =~ $field ]]; do
        text="${text#*"${BASH_REMATCH[0]}"}"
        if [ -n "${BASH_REMATCH[2]}" ]; then
            if [ "${BASH_REMATCH[1]}" = "build_root" ]; then
                GATE_DIRS+=("${BASH_REMATCH[2]}/.gate-lock")
                GATE_ROOT_NAMED=1
            else
                GATE_DIRS+=("${BASH_REMATCH[2]}")
            fi
        fi
    done
}

add_gate_dirs() {
    # Protective sources (kaarne-guard-kill.py protective_env): KAARNE_X only.
    local lock="${KAARNE_GATE_LOCK_DIR:-}" root="${KAARNE_BUILD_ROOT:-}"
    local home="${KAARNE_HOME:-}" profile="${USERPROFILE:-${HOME:-}}"
    GATE_ROOT_NAMED=0
    if [ -n "$lock" ]; then
        GATE_DIRS+=("$lock")
    fi
    if [ -n "$root" ]; then
        GATE_DIRS+=("$root/.gate-lock")
        GATE_ROOT_NAMED=1
    fi
    if [ -n "$home" ]; then
        add_config_gate_dirs "$home"
    else
        add_config_gate_dirs "$profile/.kaarne"
    fi
    if [ "$GATE_ROOT_NAMED" != "1" ]; then
        GATE_DIRS+=("$profile/.kaarne/build/.gate-lock")
    fi
}

# $1 = one lock directory. Raises GATE_MATCH (0 = not named) from INPUT_LOWER, which is JSON text (a path separator may
# be several backslashes; an escaped newline, tab, CR or quote ends a word): 2 when the text spells the lock or its
# build root as "<parent>/<name>", or a directory above them as "<parent>/<name>" at the end of a path word; 1 when it
# only has the last name of the lock or of its build root as a word ("build" is an ordinary word of a build command).
gate_dir_match() {
    local path="${1,,}" part="" prev="" k=0 tail="" parts=()
    local left='(^|[^a-z0-9_.-]|\\[nrt])' right='($|[^a-z0-9_.-])' separator='[/\\]+'
    local end='([/\\]*($|[^a-z0-9_./\\-]|[a-z0-9_.-]*[*?[])|\\[nrt"])'
    path="${path//\\/\/}"
    if [[ "$path" =~ ^/(cygdrive/)?([a-z])(/.*)?$ ]]; then
        path="${BASH_REMATCH[2]}:${BASH_REMATCH[3]}"
    fi
    while [ -n "$path" ]; do
        part="${path%%/*}"
        if [ "$part" = "$path" ]; then
            path=""
        else
            path="${path#*/}"
        fi
        if [ "$part" = ".." ] && [ "${#parts[@]}" -gt 0 ]; then
            unset "parts[$((${#parts[@]} - 1))]"
        elif [ -n "$part" ] && [ "$part" != "." ]; then
            parts+=("$part")
        fi
    done
    for ((k = 0; k < ${#parts[@]}; k++)); do
        part="${parts[k]}"
        if [[ "$part" == [a-z]: ]]; then
            continue # a whole drive
        fi
        prev=""
        if [ "$k" -gt 0 ]; then
            prev="${parts[k - 1]%:}"
        fi
        tail="$end"
        if [ "$k" -ge "$((${#parts[@]} - 2))" ]; then
            tail="$right"
            if [ "$GATE_MATCH" = "0" ] && [[ "$INPUT_LOWER" =~ $left"$part"$right ]]; then
                GATE_MATCH=1
            fi
        fi
        if [[ "$INPUT_LOWER" =~ $left"$prev":?$separator"$part"$tail ]]; then
            GATE_MATCH=2
        fi
    done
}

GATE_MATCH=0
if ! [[ "$INPUT_LOWER" =~ $KILLISH ]]; then
    # The verb is also tried with every backslash removed: bash reads r-backslash-m as rm.
    INPUT_NOBS="${INPUT_LOWER//\\/}"
    if [[ "$INPUT_LOWER" =~ $REMOVEISH ]] || [[ "$INPUT_NOBS" =~ $REMOVEISH ]]; then
        if [[ "$INPUT_LOWER" =~ $GATEISH ]]; then
            GATE_MATCH=2
        else
            add_gate_dirs
            for GATE_DIR in "${GATE_DIRS[@]}"; do
                gate_dir_match "$GATE_DIR"
            done
        fi
    fi
    if [ "$GATE_MATCH" = "0" ]; then
        # `node` and `--test` in an AGENT session's input (a human's shell is never
        # refused, so it never starts python for this) -- the analyzer refuses an unbounded hand-run `node --test`.
        NODETESTISH=0
        if [[ "$INPUT_LOWER" == *node* && "$INPUT_LOWER" == *--test* && -n "${KAARNE_AGENT_SESSION_ID:-}" ]]; then
            NODETESTISH=1
        fi
        if ! [[ "$INPUT_LOWER" =~ $TIMEOUTISH ]] && [ "$NODETESTISH" != "1" ]; then
            allow
        fi
        ADVISORY_ONLY=1
    fi
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" 2>/dev/null && pwd)" || SCRIPT_DIR=""
CORE="$SCRIPT_DIR/kaarne-guard-kill.py"

to_native_path() {
    if command -v cygpath >/dev/null 2>&1; then
        cygpath -w "$1"
    else
        printf '%s' "$1"
    fi
}

# A fresh private scratch directory, printed on stdout; returns 1 only when
# every candidate failed. mktemp's own default location first, once more
# after 200 ms (a transient AV/indexer hold), then each of $RUNNER_TEMP,
# $TMPDIR, $TEMP, $TMP and /tmp in that order.
make_work_dir() {
    local dir="" base=""
    if dir="$(mktemp -d 2>/dev/null)" && [ -n "$dir" ] && [ -d "$dir" ]; then
        printf '%s' "$dir"
        return 0
    fi
    sleep 0.2 2>/dev/null || :
    if dir="$(mktemp -d 2>/dev/null)" && [ -n "$dir" ] && [ -d "$dir" ]; then
        printf '%s' "$dir"
        return 0
    fi
    for base in "${RUNNER_TEMP:-}" "${TMPDIR:-}" "${TEMP:-}" "${TMP:-}" /tmp; do
        if [ -z "$base" ]; then
            continue
        fi
        if dir="$(mktemp -d "${base%/}/${GUARD_NAME}.XXXXXXXX" 2>/dev/null)" && [ -n "$dir" ] && [ -d "$dir" ]; then
            printf '%s' "$dir"
            return 0
        fi
    done
    return 1
}

PYTHON="${KAARNE_GUARD_KILL_PYTHON:-}"
if [ -z "$PYTHON" ]; then
    for candidate in python python3 py; do
        found="$(command -v "$candidate" 2>/dev/null)" || found=""
        # The WindowsApps python/python3 entries are Store-install stubs, not interpreters.
        if [ -n "$found" ] && [[ "${found,,}" != *windowsapps* ]]; then
            PYTHON="$found"
            break
        fi
    done
fi

if [ -z "$PYTHON" ] || ! command -v "$PYTHON" >/dev/null 2>&1; then
    if [ "$GATE_MATCH" = "1" ]; then
        allow # only a bare word like `build` brought it here: without an analyzer an ordinary `rm -rf build` stays usable
    fi
    deny_infra "the kill guard's analyzer needs python and none was found (KAARNE_GUARD_KILL_PYTHON / python / python3 / py), so the target's owner cannot be verified"
fi
if [ -z "$SCRIPT_DIR" ] || [ ! -f "$CORE" ]; then
    deny_infra "the kill guard's analyzer ($CORE) is missing, so the target's owner cannot be verified"
fi

MAP_ARGS=()
if [ -d /proc ]; then
    # Git Bash: a bare number in `kill <n>` is an MSYS pid. The analyzer
    # (native Windows python) needs the MSYS->Windows map, in a file.
    if ! command -v cygpath >/dev/null 2>&1; then
        deny_infra "cygpath is not available to hand the MSYS pid map to the analyzer"
    fi
    if ! WORK_DIR="$(make_work_dir)"; then
        WORK_DIR=""
        deny_infra "could not create a scratch directory for the MSYS pid map (mktemp failed twice, then under \$RUNNER_TEMP, \$TMPDIR, \$TEMP, \$TMP and /tmp)"
    fi
    MAP_FILE="$WORK_DIR/msys-map.txt"
    : > "$MAP_FILE"
    # Every 1-7 digit run in the input (grep -o: linear on any input size;
    # exit 1 = no digits at all, anything above 1 = grep itself failed and
    # the map cannot be trusted -> deny). The first 64 distinct numbers are
    # deduplicated in bash: no `sort`, which on a Git-less PATH is Windows'
    # own sort.exe and rejects `-u`.
    DIGIT_STATUS=0
    DIGIT_RUNS="$(printf '%s' "$INPUT" | grep -oE '[0-9]{1,7}')" || DIGIT_STATUS=$?
    if [ "$DIGIT_STATUS" -gt 1 ]; then
        deny_infra "could not scan the command for pid candidates (grep exit $DIGIT_STATUS)"
    fi
    set -f
    IFS=$'\n'
    DIGIT_LIST=($DIGIT_RUNS)
    IFS=$' \t\n'
    set +f
    declare -A SEEN_NUMBERS=()
    NUMBER_COUNT=0
    for number in ${DIGIT_LIST[@]+"${DIGIT_LIST[@]}"}; do
        if [ "$NUMBER_COUNT" -ge 64 ]; then
            break
        fi
        if [ -n "${SEEN_NUMBERS[$number]+x}" ]; then
            continue
        fi
        SEEN_NUMBERS[$number]=1
        NUMBER_COUNT=$((NUMBER_COUNT + 1))
        if [ -r "/proc/$number/winpid" ]; then
            winpid=""
            IFS= read -r winpid < "/proc/$number/winpid" 2>/dev/null || :
            if [ -n "$winpid" ]; then
                printf '%s %s\n' "$number" "$winpid" >> "$MAP_FILE"
            fi
        fi
    done
    MAP_ARGS=(--msys-map "$(to_native_path "$MAP_FILE")")
fi

STATUS=0
printf '%s' "$INPUT" | "$PYTHON" "$(to_native_path "$CORE")" ${MAP_ARGS[@]+"${MAP_ARGS[@]}"} || STATUS=$?

if [ "$STATUS" -eq 0 ]; then
    allow
fi
if [ "$STATUS" -eq 2 ]; then
    GUARD_DECIDED=1
    exit 2 # the analyzer's own deny; its reason is already on stderr
fi

# --- Step 4: the analyzer could not run ---------------------------------
deny_infra "the kill guard's analyzer (python + $CORE) could not run (exit $STATUS), so the target's owner cannot be verified"
