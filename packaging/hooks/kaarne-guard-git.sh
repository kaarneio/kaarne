#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-guard-git.sh -- PreToolUse guard hook.
#
# WHY THIS EXISTS: the report gate mechanically
# verifies a Verifier's own REPORT against a real merged tip + gate log, but
# does nothing to stop a worker's own shell from writing to the
# primary checkout in the first place. Without this script an Implementer
# could run `git -C <primary checkout> merge
# --ff-only ...` itself (merge authority is Verifier/Chief-only), and an
# Overseer could run `git worktree remove --force` in the primary checkout.
# Prose ("you have no merge authority") does not hold -- same lesson the
# report gate itself already proved: make it mechanical, at the PreToolUse
# layer, not just at report time.
#
# INSTALLATION: written into a PreToolUse hook group (matcher "^Bash$",
# type "command") inside every provisioned worktree's own
# `.claude/settings.local.json` -- Worktree.cpp's provision_worktree ->
# ensure_worktree_guard_hooks -> KaarneInitHooks.cpp's
# write_claude_guard_hooks, merged into the file copied from the primary
# (provisioning copies the primary's own untracked settings.json, so a
# settings.json generator would never take effect).
# Never installed into a human operator's own primary checkout (a `.git`
# DIRECTORY is skipped) -- a human's own root session must never be guarded
# against its own checkout.
#
# IDENTITY (KAARNE_* names only; no old name is read):
# reads its own session's AUTHORITY from KAARNE_AGENT_CAPS (the
# daemon-computed gate bits of its role binding), its role
# label from KAARNE_AGENT_ROLE (audit text only) and the repo's primary
# checkout path from KAARNE_PROJECT_ROOT -- all already in this process's
# environment at spawn time (ToolsOrchestrator.cpp's launch action;
# ApiRoutes.cpp's dashboard-launch route and both respawn sites all
# set/reapply them the same way; KAARNE_PROJECT_ROOT is the same
# env var ReportGate.cpp already trusts as "the workspace repo's primary
# checkout" -- ambient-inherited by every spawned child, no new plumbing
# needed for it).
#
# CONTRACT (Claude Code PreToolUse "command" hook, see
# code.claude.com/docs/en/hooks): stdin carries one JSON object
# with (at least) `tool_name` and `tool_input.command`. Exit 2 blocks the
# tool call; with no JSON on stdout, the blocking message comes from
# stderr. Exit 0 (or any non-2 code) lets the call proceed through the
# normal permission flow.
#
# FAILS CLOSED.
# Because ANY non-2 exit is an allow, a guard that crashes, aborts or cannot
# find one of its own tools silently allows the very command it exists to
# stop. For example, a daemon-run test job's bash with no
# Git `usr\bin` on PATH hits `mktemp -d || exit 0` with "mktemp:
# command not found", and every Implementer merge would come back ALLOWED.
# So now:
#   - every deliberate outcome goes through allow()/deny() below; the EXIT
#     trap turns ANY other exit (set -e/-u abort, a signal, a missing tool)
#     into exit 2 with a "guard could not run: ..." denial message;
#   - matching uses bash builtins only ([[ ]], ${s,,}) -- a missing grep/tr
#     (or pipefail's SIGPIPE on `printf | grep -q`) can no longer turn a
#     match into "no match" and so into an allow;
#   - PATH gets /usr/bin:/bin appended (a missing Git `usr\bin` is the trigger above);
#   - an input the guard cannot parse is denied when it mentions git at all;
#   - the scratch directory (only the Verifier attestation path needs one)
#     is retried once after 200 ms, then tried under $RUNNER_TEMP, $TMPDIR,
#     $TEMP, $TMP and /tmp, and only then denied.
# The one deliberate allow that is not a positive check is the LEGACY ALLOW
# below.
set -Eeuo pipefail

GUARD_NAME="kaarne-guard-git"
GUARD_DECIDED=0
GUARD_FAIL_AT=""
WORK_DIR=""

guard_on_exit() {
    local rc=$?
    if [ -n "$WORK_DIR" ]; then
        rm -rf "$WORK_DIR" 2>/dev/null || :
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

# Git for Windows' usr/bin/bash.exe started directly (not through the
# bin/bash.exe wrapper, which fixes PATH itself) by a process whose PATH has
# no Git `usr\bin` finds no coreutils at all. Appending never shadows
# anything the caller put first.
PATH="${PATH:+${PATH}:}/usr/bin:/bin"

# Read stdin before any decision, so the caller's pipe is always drained.
INPUT_RAW=""
INPUT_READ_OK=1
INPUT_RAW="$(cat)" || INPUT_READ_OK=0

# Who the caller is, what it may do, which daemon it
# talks to and which primary checkout it protects come from the KAARNE_* names
# only (no old name is a source any more).
ROLE="${KAARNE_AGENT_ROLE:-}"
CAPS="${KAARNE_AGENT_CAPS:-}"
PRIMARY="${KAARNE_PROJECT_ROOT:-}"
DAEMON_URL="${KAARNE_DAEMON_URL:-}"
DAEMON_TOKEN="${KAARNE_DAEMON_TOKEN:-}"
AGENT_SESSION_ID="${KAARNE_AGENT_SESSION_ID:-}"

# --- Role capabilities.
# The authority is the session's role BINDING, resolved
# by the daemon from the code table in src/kaarne/Orchestrator/PolicyGates.hpp
# (policy key x harness family) and exported at spawn/respawn as
# KAARNE_AGENT_CAPS -- a decimal bit set. This hook never maps a NAME to a
# right any more: KAARNE_AGENT_ROLE is only the audit label. The bit values
# below are ONE marked line each; tests/guard_git_script_test.cpp fails if
# they differ from the C++ enum (edit both, and the .ps1 twin, together).
# Deny by default: unset, empty or non-numeric KAARNE_AGENT_CAPS = no bits
# (a session spawned before this hook's daemon exported it, an ad-hoc
# session, a Codex reviewer, anything unresolvable).
GUARD_CAP_PRIMARY_WRITE_ANY=4
GUARD_CAP_PRIMARY_MERGE_FF_GATED=8

# $1 = one capability bit. True only when KAARNE_AGENT_CAPS is a plain
# decimal number holding that bit.
has_cap() {
    case "$CAPS" in
        "" | *[!0-9]*) return 1 ;;
    esac
    # Bound the length so arithmetic can never overflow into a sign flip.
    [ "${#CAPS}" -le 9 ] || return 1
    [ $(( 10#$CAPS & $1 )) -ne 0 ]
}

# Best-effort audit line via the daemon (POST /internal/agent-session-
# guard-refusals -> server.log + a note on the session's origin task) --
# never lets a curl/python failure change the outcome; the decision has
# already been made by the time this runs. Used for every deny AND for the
# LEGACY ALLOW line below. KAARNE_DAEMON_URL/TOKEN/
# AGENT_SESSION_ID are the same three env vars every worker session already
# carries for every other internal-route call this codebase makes. Piped
# (python | curl --data-binary @-), so it needs no scratch file; every
# `|| :` in here is on this audit-only path and can never flip a decision.
post_guard_log() {
    local log_reason="$1"
    if [ -n "$DAEMON_URL" ] && [ -n "$DAEMON_TOKEN" ] && command -v curl >/dev/null 2>&1 && command -v python >/dev/null 2>&1; then
        printf '%s' "${COMMAND_TEXT:-}" | python -c '
import json, sys
session_id, role, reason = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    command = sys.stdin.buffer.read().decode("utf-8", "replace")
except Exception:
    command = ""
payload = {"sessionId": session_id, "role": role, "reason": reason, "command": command}
sys.stdout.buffer.write(json.dumps(payload).encode("utf-8"))
' "$AGENT_SESSION_ID" "$ROLE" "$log_reason" 2>/dev/null \
            | curl -s -m 5 -X POST "${DAEMON_URL%/}/internal/agent-session-guard-refusals" \
                -H "Authorization: Bearer ${DAEMON_TOKEN}" \
                -H "X-Kaarne-Client-Build: hooks/kaarne-guard-git.sh" -H "X-Kaarne-Client-Protocol: 1" \
                -H "Content-Type: application/json" \
                --data-binary @- >/dev/null 2>&1 || :
    fi
}

# Every deny: the reason goes to stderr FIRST (the part Claude Code shows),
# then the best-effort audit line.
deny() {
    GUARD_DECIDED=1
    printf '%s\n' "$1" >&2
    post_guard_log "$1"
    exit 2
}

# The guard itself could not reach a decision -- never an allow.
deny_infra() {
    deny "${GUARD_NAME}: guard could not run: $1 — command denied; retry or ask the owner"
}

# Chief: full authority, no further checks (the
# Chief is the one role this guard was never meant to constrain). Checked
# before anything that could fail, so the Chief is never locked out by the
# guard's own infrastructure.
if has_cap "$GUARD_CAP_PRIMARY_WRITE_ANY"; then
    allow
fi

if [ -z "$PRIMARY" ]; then
    # Can't identify what to protect at all. Blocking every git write on a
    # machine/session that simply never got KAARNE_PROJECT_ROOT would be a
    # much bigger regression than the narrow risk this leaves open --
    # allow here (contrast with ReportGate.cpp's own apply_report_gate,
    # which fails CLOSED on the same unset var: that path only gates an
    # opt-in evidence submission, not ordinary shell use). A scope
    # decision, not a guard-infrastructure failure, and kept deliberately.
    allow
fi

if [ "$INPUT_READ_OK" != "1" ]; then
    deny_infra "could not read the hook input on stdin"
fi

# Quick path: no "git" anywhere in the raw hook input means no git
# invocation -- a strict subset of the "no git word" allow further down
# (JSON escaping never alters ASCII letters), decided without python or a
# scratch directory, so an infrastructure failure can only ever affect
# git-bearing commands.
INPUT_LOWER="${INPUT_RAW,,}"
if [[ "$INPUT_LOWER" != *git* ]]; then
    allow
fi

# --- Extract tool_name + tool_input.command -------------------------------
# No `jq` dependency (not guaranteed present on every dev box this ships
# to) -- `python` reads the raw JSON on stdin and writes the tool name on
# the first line of stdout, the command text after it (UTF-8 bytes, no
# shell-quoting/escaping hazard). Exit 3 = not a JSON object.
TOOL_NAME=""
COMMAND_TEXT=""
PARSE_OK=0
if command -v python >/dev/null 2>&1; then
    PARSED=""
    if PARSED="$(printf '%s' "$INPUT_RAW" | python -c '
import json, sys
data = json.loads(sys.stdin.buffer.read().decode("utf-8"))
if not isinstance(data, dict):
    sys.exit(3)
tool_name = data.get("tool_name", "") or ""
tool_input = data.get("tool_input", {})
command = ""
if isinstance(tool_input, dict):
    command = tool_input.get("command", "") or ""
if not isinstance(tool_name, str) or not isinstance(command, str):
    sys.exit(3)
sys.stdout.buffer.write((tool_name.replace("\n", " ") + "\n" + command).encode("utf-8"))
' 2>/dev/null)"; then
        TOOL_NAME="${PARSED%%$'\n'*}"
        if [[ "$PARSED" == *$'\n'* ]]; then
            COMMAND_TEXT="${PARSED#*$'\n'}"
        fi
        PARSE_OK=1
    fi
fi

if [ "$PARSE_OK" != "1" ]; then
    # `python` missing or broken, or the input is not a JSON object. The
    # quick path above already let through everything that cannot be git;
    # what is left mentions git and cannot be checked, so it is denied.
    # (A raw scan of the blob would miss a JSON-escaped
    # `C:\\Projects\\kaarne` path -- an allow on failure.)
    deny_infra "could not parse the hook input (python missing or failed, or the input is not a JSON object), so this git command cannot be checked"
fi

if [ -z "$COMMAND_TEXT" ]; then
    # Genuinely no command text -- fall back to scanning the RAW stdin JSON
    # blob itself. Deliberately over-inclusive rather than under-inclusive:
    # a security guard must fail toward MORE scrutiny, never toward
    # silently checking nothing.
    COMMAND_TEXT="$INPUT_RAW"
fi

# Defensive only -- the settings.json matcher ("^Bash$") already restricts
# which tool calls reach this script at all; an EMPTY tool name is never
# treated as "not Bash", only an explicitly DIFFERENT one is skipped.
if [ -n "$TOOL_NAME" ] && [ "$TOOL_NAME" != "Bash" ]; then
    allow
fi

# --- Normalize: case-insensitive, either slash direction ------------------
normalize() {
    local s="$1"
    s="${s//\\//}"
    s="${s,,}"
    while [ "${#s}" -gt 1 ] && [ "${s: -1}" = "/" ]; do
        s="${s%/}"
    done
    printf '%s' "$s"
}

PRIMARY_NORM="$(normalize "$PRIMARY")"
COMMAND_NORM="$(normalize "$COMMAND_TEXT")"

# --- Lane branches -------------------------------------------------------------
# A lane branch (refs/heads/kaarne/lane-<name>) is the new shared trust
# boundary: refs are shared by every worktree, so `git update-ref`/`git
# branch`/`git symbolic-ref` naming one moves the lane from ANY checkout --
# the path-only rule below would let a worker do it from its own worktree.
# A lane moves only through the git tool's lane verbs (they run inside the
# daemon, never through this hook). So: a command that names kaarne/lane-
# anywhere and runs one of those three git verbs is DENIED for every role,
# whatever path it targets; only primary-write-any (the Chief, allowed
# at the top) passes. Checked HERE, before the "doesn't reference the
# primary" allow. Fails closed on purpose: every segment is scanned, heredoc
# bodies included; a `git` word anywhere in a segment counts (eval, `bash
# -c "..."`, xargs, env, `$(...)` wrappers); the verb is the first non-option
# word after it (-C/-c/--git-dir/--work-tree/--namespace/--super-prefix/
# --config-env take a value). Quotes, backticks, parentheses and braces are
# stripped from each word. The .ps1 twin implements the same rule.
lane_ref_verb_in() {
    local text="$1" seg tok verb
    local -a toks
    text="${text//&&/$'\n'}"
    text="${text//||/$'\n'}"
    text="${text//;/$'\n'}"
    text="${text//|/$'\n'}"
    while IFS= read -r seg; do
        set -f
        IFS=$' \t\r' read -r -a toks <<< "$seg" || :
        set +f
        local n="${#toks[@]}" i=0
        while [ "$i" -lt "$n" ]; do
            tok="$(lane_word "${toks[$i]}")"
            i=$((i + 1))
            case "$tok" in
                git | git.exe | */git | */git.exe) ;;
                *) continue ;;
            esac
            while [ "$i" -lt "$n" ]; do
                tok="$(lane_word "${toks[$i]}")"
                case "$tok" in
                    -c | --git-dir | --work-tree | --namespace | --super-prefix | --config-env) i=$((i + 2)) ;;
                    -*) i=$((i + 1)) ;;
                    *) break ;;
                esac
            done
            if [ "$i" -lt "$n" ]; then
                verb="$(lane_word "${toks[$i]}")"
                case "$verb" in
                    update-ref | branch | symbolic-ref)
                        printf '%s' "$verb"
                        return 0
                        ;;
                esac
            fi
        done
    done <<< "$text"
    return 0
}

# One word with quotes, backticks, parentheses and braces removed.
lane_word() {
    local w="$1"
    w="${w//\"/}"
    w="${w//\'/}"
    w="${w//\`/}"
    w="${w//\(/}"
    w="${w//\)/}"
    w="${w//\{/}"
    w="${w//\}/}"
    printf '%s' "$w"
}

if [[ "$COMMAND_NORM" == *"kaarne/lane-"* ]]; then
    LANE_REF_VERB="$(lane_ref_verb_in "$COMMAND_NORM")"
    if [ -n "$LANE_REF_VERB" ]; then
        deny "orchestrator-guard (LANE): role=\"${ROLE:-<none>}\" ran \`git ${LANE_REF_VERB}\` in a command naming a lane branch (refs/heads/kaarne/lane-*). A lane branch is moved only through the git tool's lane verbs, never from a shell -- in any checkout, your own worktree included."
    fi
fi

# Literal substring match (a quoted pattern inside [[ == ]] is never a
# glob) -- a path can legitimately contain characters ([, *, etc.) that
# would otherwise be misread as pattern metacharacters.
if [[ "$COMMAND_NORM" != *"$PRIMARY_NORM"* ]]; then
    allow # doesn't reference the primary checkout at all
fi

# Word match without grep's \b: the word, preceded by start-of-text or a
# non-word character and followed by one or end-of-text -- the same
# boundaries `grep -E '\bword\b'` used (a newline is a non-word character).
WORD_BEFORE='(^|[^[:alnum:]_])'
WORD_AFTER='([^[:alnum:]_]|$)'

GIT_WORD_RE="${WORD_BEFORE}git${WORD_AFTER}"
if ! [[ "$COMMAND_NORM" =~ $GIT_WORD_RE ]]; then
    allow # references the path, but nothing that looks like a git invocation
fi

# --- Per-segment tokenised verb detection ----------------------------------
# Blanking the
# primary path out of the whole command line and then scanning EVERYTHING
# ELSE for a write-verb WORD anywhere on the line is wrong, for two
# reasons: (1) an unrelated `echo "... worktree ..."` chained after a
# read-only `git -C <primary> log` denied the whole call, because "worktree"
# matched as a bare substring of the WHOLE line, not of any git invocation;
# (2) a write verb running in the CALLER'S OWN worktree (via cwd, no `-C`,
# chained after a read-only `git -C <primary> log`) was denied too, because
# the verb and the primary path merely coexisted somewhere on the same
# line, not because the verb's OWN git invocation targeted primary.
#
# So: split on `;`, `&&`, `||`, `|` and newlines into per-command
# SEGMENTS; a verb is matched ONLY as the first non-option word after a
# `git` token that STARTS that segment (optionally past a leading
# `NAME=value` env-assignment prefix), and the target it's bound to is
# THAT segment's own `-C <path>` (if present) or the cwd carried forward
# from the nearest earlier `cd <path>` segment in the SAME command line --
# never the whole line's text. This makes a glob_escape/
# COMMAND_NORM_SANS_PATH path-blanking trick unnecessary: a verb word that
# happens to be a substring of the primary PATH itself (the
# "...-checkout-dir" regression test below) can never be picked up, because
# only the token immediately after `git`/`-C <path>` is ever read as a verb.
#
# A heredoc BODY (the `git commit -F - <<'EOF' ... EOF` shape)
# is stdin DATA for the command that opened it,
# not more shell syntax, and is skipped outright -- UNLESS that heredoc
# feeds a shell that will EXECUTE it verbatim (`bash`/`sh`/`pwsh` with no
# `-c`, i.e. heredoc-as-script), in which case a bare `git` mention inside
# it cannot be statically verified and FAILS CLOSED. `eval "..."`/
# `bash -c "..."`/`sh -c "..."` bodies are equally opaque to this
# word-splitting tokenizer (a quoted multi-word string is not reassembled
# into one token) -- a `git` mention
# after `eval`/`-c` also fails CLOSED rather than being silently parsed
# wrong.

# The write-capable verb list. `worktree` is listed whole (not
# just "worktree remove/prune") -- `git
# worktree remove --force` run IN the primary checkout is one case, but
# `worktree` is treated as one blocked category alongside merge/
# checkout/reset/etc, not narrowed to specific subcommands.
is_write_verb() {
    case "$1" in
        merge | checkout | reset | rebase | worktree | config | stash | commit | push | update-ref | branch | symbolic-ref) return 0 ;;
        *) return 1 ;;
    esac
}

# $1 = one word; true if it looks like a git CLI option (leading '-').
looks_like_option() { case "$1" in -*) return 0 ;; *) return 1 ;; esac; }

# Strips one matching pair of surrounding quotes (same convention
# extract_merge_refs's own token cleanup above already uses).
strip_quotes() {
    local tok="$1"
    tok="${tok#\"}"; tok="${tok%\"}"
    tok="${tok#\'}"; tok="${tok%\'}"
    printf '%s' "$tok"
}

# $1 = a path token (possibly quoted, possibly backslash/mixed-case). True
# if it normalizes to the primary checkout itself or a path underneath it.
path_is_primary() {
    local norm
    norm="$(normalize "$(strip_quotes "$1")")"
    [ "$norm" = "$PRIMARY_NORM" ] || [[ "$norm" == "$PRIMARY_NORM"/* ]]
}

# Globals threaded across the whole command line, in segment order.
CWD_TARGET_NORM=""       # most recent `cd` target: "$PRIMARY_NORM" or "__not_primary__" or "" (never cd'd)
DANGEROUS_OPAQUE_BODY="" # non-empty => a reason to fail closed (eval/-c/heredoc-to-shell)
MATCHED_VERBS=""

# $1 = one already-split-on-`;`/`&&`/`||`/`|`/newline segment.
process_segment() {
    local seg="$1"
    local -a toks=()
    local tok
    set -f
    local IFS_SAVE="$IFS"
    IFS=$' \t'
    for tok in $seg; do
        toks+=("$tok")
    done
    IFS="$IFS_SAVE"
    set +f
    local n="${#toks[@]}"
    if [ "$n" -eq 0 ]; then
        return
    fi

    # Skip leading NAME=value env-assignment tokens (`FOO=bar git ...`) --
    # without this, prefixing a write with a harmless-looking env var would
    # have silently slipped past segment-head detection below.
    local head=0
    while [ "$head" -lt "$n" ] && [[ "${toks[$head]}" =~ ^[A-Za-z_][A-Za-z0-9_]*= ]]; do
        head=$((head + 1))
    done
    if [ "$head" -ge "$n" ]; then
        return
    fi
    local head_lower="${toks[$head],,}"

    if [ "$head_lower" = "cd" ]; then
        local i=$((head + 1))
        while [ "$i" -lt "$n" ] && looks_like_option "${toks[$i]}"; do
            i=$((i + 1))
        done
        if [ "$i" -lt "$n" ]; then
            if path_is_primary "${toks[$i]}"; then
                CWD_TARGET_NORM="$PRIMARY_NORM"
            else
                CWD_TARGET_NORM="__not_primary__"
            fi
        fi
        return
    fi

    if [ "$head_lower" = "eval" ]; then
        local rest="${seg#*"${toks[$head]}"}"
        if [[ "${rest,,}" =~ $GIT_WORD_RE ]]; then
            DANGEROUS_OPAQUE_BODY="an \`eval\` body mentions \`git\`, which cannot be statically verified -- run the git command directly instead of through eval"
        fi
        return
    fi

    case "$head_lower" in
        bash | sh | pwsh | powershell | powershell.exe)
            local i=$((head + 1)) saw_c=0
            while [ "$i" -lt "$n" ]; do
                local low="${toks[$i],,}"
                if [ "$low" = "-c" ] || [ "$low" = "/c" ]; then
                    saw_c=1
                    i=$((i + 1))
                    break
                fi
                i=$((i + 1))
            done
            if [ "$saw_c" -eq 1 ]; then
                local rest="" j
                for ((j = i; j < n; j++)); do
                    rest+="${toks[$j]} "
                done
                if [[ "${rest,,}" =~ $GIT_WORD_RE ]]; then
                    DANGEROUS_OPAQUE_BODY="a \`${toks[$head]} -c\`/\`/c\` body mentions \`git\`, which cannot be statically verified -- run the git command directly instead of through $head_lower -c"
                fi
            fi
            return
            ;;
    esac

    if [ "$head_lower" != "git" ]; then
        return
    fi

    local i=$((head + 1)) target=""
    while [ "$i" -lt "$n" ] && looks_like_option "${toks[$i]}"; do
        if [ "${toks[$i]}" = "-C" ]; then
            i=$((i + 1))
            if [ "$i" -lt "$n" ]; then
                target="${toks[$i]}"
                i=$((i + 1))
            fi
        else
            i=$((i + 1))
        fi
    done
    if [ "$i" -ge "$n" ]; then
        return # `git` with no subcommand at all -- nothing to check
    fi
    local verb="${toks[$i],,}"

    if [ -n "$target" ]; then
        if ! path_is_primary "$target"; then
            return
        fi
    else
        if [ "$CWD_TARGET_NORM" != "$PRIMARY_NORM" ]; then
            return
        fi
    fi

    if is_write_verb "$verb"; then
        MATCHED_VERBS="$MATCHED_VERBS $verb"
    fi
}

# Splits one chunk of text (already heredoc-free) on `;`, `&&`, `||`, `|`
# and newlines, in order, and feeds each resulting segment to
# process_segment() above.
split_and_process() {
    local text="$1"
    text="${text//&&/$'\n'}"
    text="${text//||/$'\n'}"
    text="${text//;/$'\n'}"
    text="${text//|/$'\n'}"
    local seg
    while IFS= read -r seg; do
        process_segment "$seg"
    done <<< "$text"
}

# Heredoc-aware line walk: a heredoc BODY (between the opening `<<[-]DELIM`
# line and a line that is EXACTLY the delimiter) is buffered out of the
# text handed to split_and_process() -- it is stdin DATA for whatever
# opened it, never more shell syntax -- except that a body fed to a shell
# that will EXECUTE it verbatim (`bash`/`sh`/`pwsh` with no `-c`) is scanned
# for a bare `git` mention and fails CLOSED if found, same reasoning as the
# eval/`-c` case above.
IN_HEREDOC=0
HEREDOC_DELIM=""
HEREDOC_RECEIVER=""
SEGMENT_BUFFER=""
while IFS= read -r RAW_LINE || [ -n "$RAW_LINE" ]; do
    LINE="${RAW_LINE%$'\r'}"
    if [ "$IN_HEREDOC" -eq 1 ]; then
        if [ "$LINE" = "$HEREDOC_DELIM" ]; then
            IN_HEREDOC=0
        else
            case "$HEREDOC_RECEIVER" in
                bash | sh | pwsh | powershell)
                    if [[ "${LINE,,}" =~ $GIT_WORD_RE ]]; then
                        DANGEROUS_OPAQUE_BODY="a heredoc body fed to \`$HEREDOC_RECEIVER\` mentions \`git\`, which cannot be statically verified -- run the git command directly instead"
                    fi
                    ;;
            esac
        fi
        continue
    fi

    SEGMENT_BUFFER="${SEGMENT_BUFFER:+$SEGMENT_BUFFER$'\n'}$LINE"

    if [[ "$LINE" =~ \<\<-?[[:space:]]*[\'\"]?([A-Za-z_][A-Za-z0-9_]*)[\'\"]? ]]; then
        HEREDOC_DELIM="${BASH_REMATCH[1]}"
        IN_HEREDOC=1
        HEREDOC_RECEIVER="$(printf '%s' "$LINE" | awk '{print tolower($1)}')"
    fi
done <<< "$COMMAND_TEXT"
if [ -n "$SEGMENT_BUFFER" ]; then
    split_and_process "$SEGMENT_BUFFER"
fi

if [ -n "$DANGEROUS_OPAQUE_BODY" ]; then
    deny "orchestrator-guard: role=\"${ROLE:-<none>}\" command against the primary checkout (\"${PRIMARY}\") could not be safely checked -- $DANGEROUS_OPAQUE_BODY."
fi

if [ -z "$MATCHED_VERBS" ]; then
    allow # no segment's git invocation targets the primary checkout with a write verb -- read-only, allowed
fi

# Verifier's one carve-out: EXACTLY `merge --ff-only`, nothing chained
# alongside it. `--ff-only` is a literal CLI flag -- checked against the
# ORIGINAL (non-normalized) command text, not the lowercased copy, since
# flag casing is meaningful to git itself.
HAS_FFONLY=0
if [[ "$COMMAND_TEXT" == *"--ff-only"* ]]; then
    HAS_FFONLY=1
fi

# The carve-out must not exit 0 right here for ANY Verifier ff-only merge --
# that would let a read-only Verifier merge a branch it had
# never gated, after only reading the Implementer's logs. The report gate only
# guards the later REPORT; the merge itself would already have landed. So the
# merge must be backed by a green gate attestation the daemon holds for the
# EXACT sha being merged, taken by THIS session (a succeeded `build
# action=test`, or `build action=attest` over the Verifier's own gate log).
#
# Fails CLOSED at every step: once we know a Verifier is about to move the
# primary checkout's tip, "couldn't verify" must mean "don't merge" -- the
# Chief (exempt above) can always land it by hand. The daemon computes the
# verdict (GET /internal/gate-attestations, Storage::check_gate_attestation
# -- the same function the report gate uses); this script only resolves the ref
# to a sha (read-only rev-parse) and relays the daemon's one boolean + reason,
# so the .sh and .ps1 twins can't drift on policy.

# Every non-option argument after the `merge` word, one per line, up to the
# next shell separator. Case-preserving (ref names are case-sensitive);
# plain surrounding quotes are stripped. Split with word splitting under
# noglob (this runs in its own $(...) subshell, so `set -f` and IFS never
# leak) rather than here-strings, which may need a temp file.
extract_merge_refs() {
    local text="$1"
    text="${text//&&/$'\n'}"
    text="${text//||/$'\n'}"
    text="${text//;/$'\n'}"
    text="${text//|/$'\n'}"
    set -f
    local line tok seen
    local -a lines toks
    IFS=$'\n'
    lines=($text)
    IFS=$' \t\n'
    for line in ${lines[@]+"${lines[@]}"}; do
        toks=($line)
        seen=0
        for tok in ${toks[@]+"${toks[@]}"}; do
            if [ "$seen" -eq 1 ]; then
                tok="${tok#\"}"; tok="${tok%\"}"; tok="${tok#\'}"; tok="${tok%\'}"
                case "$tok" in
                    -*|"") continue ;;
                esac
                printf '%s\n' "$tok"
            elif [ "${tok,,}" = "merge" ]; then
                seen=1
            fi
        done
    done
}

# Echoes the daemon's reason string out of a JSON body (python when present,
# a best-effort sed otherwise -- the reason is informational; the decision
# itself only ever keys off "allowed":true).
json_reason() {
    local file="$1" out=""
    if command -v python >/dev/null 2>&1; then
        out="$(python -c '
import json, sys
try:
    with open(sys.argv[1], "r", encoding="utf-8") as f:
        data = json.load(f)
    reason = data.get("reason") or (data.get("error") or {}).get("message") or ""
    sys.stdout.write(str(reason))
except Exception:
    pass
' "$file" 2>/dev/null)" || out=""
    fi
    if [ -z "$out" ]; then
        out="$(sed -n 's/.*"reason":"\([^"]*\)".*/\1/p' "$file" 2>/dev/null | head -n 1)" || out=""
    fi
    printf '%s' "$out"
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

GATE_REASON=""
if has_cap "$GUARD_CAP_PRIMARY_MERGE_FF_GATED" && [ "$MATCHED_VERBS" = " merge" ] && [ "$HAS_FFONLY" -eq 1 ]; then
    MERGE_REFS="$(extract_merge_refs "$COMMAND_TEXT")"
    # One ref per line, none containing whitespace (they were split on it),
    # so plain word splitting under noglob counts them exactly.
    set -f
    MERGE_REF_LIST=($MERGE_REFS)
    set +f
    MERGE_REF_COUNT="${#MERGE_REF_LIST[@]}"
    SESSION_ID="$AGENT_SESSION_ID"
    GATE_PREFIX="orchestrator-guard (REPORT-GATE-4): Verifier \`merge --ff-only\` into the primary checkout (\"${PRIMARY}\") refused --"
    if [ "$MERGE_REF_COUNT" != "1" ]; then
        GATE_REASON="$GATE_PREFIX could not identify exactly ONE ref to merge in the command (found ${MERGE_REF_COUNT:-0}). Run a plain \`git -C <primary> merge --ff-only <branch-or-sha>\` with nothing else merged in the same call."
    else
        MERGE_REF="${MERGE_REF_LIST[0]}"
        MERGE_SHA="$(git -C "$PRIMARY" rev-parse --verify --quiet "${MERGE_REF}^{commit}" 2>/dev/null)" || MERGE_SHA=""
        MERGE_SHA="${MERGE_SHA//[$'\r\n']/}"
        if [ -z "$MERGE_SHA" ]; then
            GATE_REASON="$GATE_PREFIX \"${MERGE_REF}\" does not resolve to a commit in the primary checkout, so there is no exact sha to check a gate attestation against."
        elif [ -z "$SESSION_ID" ] || [ -z "$DAEMON_URL" ] || [ -z "$DAEMON_TOKEN" ]; then
            GATE_REASON="$GATE_PREFIX this shell has no KAARNE_AGENT_SESSION_ID/KAARNE_DAEMON_URL/KAARNE_DAEMON_TOKEN, so the daemon's gate attestation for ${MERGE_SHA} cannot be checked. A merge is only allowed with a verifiable green gate."
        elif ! command -v curl >/dev/null 2>&1; then
            GATE_REASON="$GATE_PREFIX curl is not available to ask the daemon for the gate attestation of ${MERGE_SHA}."
        else
            if ! WORK_DIR="$(make_work_dir)"; then
                WORK_DIR=""
                deny_infra "could not create a scratch directory for the gate-attestation check of ${MERGE_SHA} (mktemp failed twice, then under \$RUNNER_TEMP, \$TMPDIR, \$TEMP, \$TMP and /tmp)"
            fi
            ATTEST_BODY="$WORK_DIR/attestation.json"
            ATTEST_CODE="$(curl -s -m 10 -G -o "$ATTEST_BODY" -w '%{http_code}' \
                -H "Authorization: Bearer ${DAEMON_TOKEN}" \
                -H "X-Kaarne-Client-Build: hooks/kaarne-guard-git.sh" -H "X-Kaarne-Client-Protocol: 1" \
                --data-urlencode "commit=${MERGE_SHA}" \
                --data-urlencode "session=${SESSION_ID}" \
                "${DAEMON_URL%/}/internal/gate-attestations" 2>/dev/null)" || ATTEST_CODE="${ATTEST_CODE:-000}"
            if [ "$ATTEST_CODE" = "200" ] && grep -q '"allowed":true' "$ATTEST_BODY" 2>/dev/null; then
                allow # a green gate by THIS session on EXACTLY this sha -- the one allowed shape
            fi
            # LEGACY ALLOW: a daemon
            # that PREDATES the gate-attestation check has no /internal/gate-attestations
            # route at all and answers exactly 404 (every current daemon
            # answers 200/400/401/500 there, never 404). Until that daemon is
            # redeployed, nothing can attest, so denying would lock every
            # Verifier out of every merge -- instead, behave exactly as the
            # earlier hook did (allow) but say so, loudly, on
            # stderr+stdout and in the daemon's own audit log. Only a daemon
            # that ALSO identifies itself on GET /api/version (200 with a
            # "version" value) gets this treatment; any other 404 source is
            # not a kaarne daemon and is denied. No flag, no env var: this
            # path exists only while the running daemon lacks the route and
            # vanishes the moment a redeploy carries it.
            if [ "$ATTEST_CODE" = "404" ]; then
                VERSION_BODY="$WORK_DIR/version.json"
                VERSION_CODE="$(curl -s -m 10 -o "$VERSION_BODY" -w '%{http_code}' "${DAEMON_URL%/}/api/version" 2>/dev/null)"
                DAEMON_VERSION="$(sed -n 's/.*"version":"\([^"]*\)".*/\1/p' "$VERSION_BODY" 2>/dev/null | head -n 1)"
                if [ "$VERSION_CODE" = "200" ] && [ -n "$DAEMON_VERSION" ]; then
                    WEB_FINGERPRINT="$(sed -n 's/.*"fingerprint":"\([^"]*\)".*/\1/p' "$VERSION_BODY" 2>/dev/null | head -n 1)"
                    LEGACY_LINE="kaarne-guard-git: LEGACY ALLOW — daemon ${DAEMON_VERSION}${WEB_FINGERPRINT:+ (web ${WEB_FINGERPRINT:0:12})} has no gate-attestation route; this merge is NOT attested (arm by redeploying) [ref ${MERGE_REF} = ${MERGE_SHA}, session ${SESSION_ID}]"
                    printf '%s\n' "$LEGACY_LINE" >&2
                    printf '%s\n' "$LEGACY_LINE"
                    post_guard_log "$LEGACY_LINE"
                    allow
                fi
                GATE_REASON="$GATE_PREFIX the daemon at ${DAEMON_URL} answered 404 for the gate-attestation route, but GET /api/version did not identify a Kaarne daemon (HTTP ${VERSION_CODE:-none}), so this is not the legacy-daemon case. A merge is only allowed with a verifiable green gate."
            fi
            DAEMON_REASON="$(json_reason "$ATTEST_BODY")"
            if [ -n "$GATE_REASON" ]; then
                : # already decided (the non-kaarne 404 above)
            elif [ "$ATTEST_CODE" != "200" ]; then
                GATE_REASON="$GATE_PREFIX the daemon's gate-attestation check for ${MERGE_SHA} did not answer (HTTP ${ATTEST_CODE:-none}${DAEMON_REASON:+: $DAEMON_REASON}). A merge is only allowed with a verifiable green gate."
            else
                GATE_REASON="$GATE_PREFIX \"${MERGE_REF}\" is ${MERGE_SHA}: ${DAEMON_REASON:-no matching gate attestation for this session}"
            fi
        fi
    fi
fi

# --- Deny -------------------------------------------------------------
REASON="orchestrator-guard: role=\"${ROLE:-<none>}\" attempted a write-capable git command (verb(s):${MATCHED_VERBS}) against the primary checkout (\"${PRIMARY}\"). Merge/write authority there belongs to the Verifier (merge --ff-only only, after a green gate) or the Chief/owner -- never an Implementer/Investigator/Overseer. Submit your work via orchestrator(report) instead of touching the primary checkout's own shell yourself."
if [ -n "$GATE_REASON" ]; then
    REASON="$GATE_REASON"
fi

deny "$REASON"
