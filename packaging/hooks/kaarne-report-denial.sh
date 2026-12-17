#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# kaarne-report-denial.sh -- PermissionDenied hook.
#
# WHY THIS EXISTS: Claude Code's OWN auto-mode
# classifier ("[Modify Shared Resources]") can deny a worker session's `git -C
# <primary checkout> merge --ff-only <branch>` after allowing others --
# the Chief would only learn of each denial by reading the worker's
# own transcript prose; the exact denied command text isn't even shown in
# the harness's own "Recently denied" list (it shows the model's
# description instead). The SAME classifier can also hit
# a Verifier's read-only `git merge-base`+`git log`
# combo (matching the word "merge" in the command text) or an Implementer's
# `git add` naming a "Schema"-matched file. Prose reporting doesn't scale --
# this script is the mechanical fix: a dumb audit trail POSTed to the
# daemon the moment the classifier denies ANYTHING, so it shows up on the
# board immediately instead of requiring a Lead to go read a transcript.
#
# THIS IS NOT A GUARD: unlike kaarne-guard-git.sh/kaarne-guard-kill.sh (which
# run PreToolUse and can themselves exit 2 to BLOCK a call before it ever
# reaches Claude Code's own permission flow), this script runs on
# PermissionDenied -- the call has ALREADY been refused by the classifier
# by the time this fires. Its own exit code changes nothing about the
# outcome; it exists purely to make that refusal visible. Never gates
# anything itself, never should.
#
# INSTALLATION: written into a PermissionDenied hook group (no matcher --
# every denied tool is worth a row, not just Bash) inside every provisioned
# worktree's own `.claude/settings.local.json` -- Worktree.cpp's
# provision_worktree -> (the PermissionDenied-hook-registration sibling of
# ensure_worktree_guard_hooks) -> KaarneInitHooks.cpp's
# write_claude_denial_hook. Same honest-skip as the two guard scripts:
# never installed into a human operator's own primary checkout (a `.git`
# DIRECTORY is skipped), and skipped entirely if this script itself isn't
# checked out in the worktree.
#
# IDENTITY: reads KAARNE_AGENT_SESSION_ID/KAARNE_DAEMON_URL/KAARNE_DAEMON_TOKEN
# (only these names) from its own process environment at hook-fire time -- the same three vars
# every worker session already carries for every other internal-route call
# (see kaarne-guard-git.sh's own post_guard_log for the identical
# convention). No role logic at all: unlike the two guards, this script
# never decides anything, so there is nothing here for a role to be exempt
# FROM.
#
# CONTRACT (Claude Code PermissionDenied "command" hook, same family as the
# PreToolUse hooks documented at code.claude.com/docs/en/hooks): stdin
# carries one JSON object with (at least) `tool_name` and `tool_input`; the
# classifier's own denial reason, when Claude Code includes one, arrives
# under a `reason` or `message` key (both are checked, in that order, best-
# effort -- the daemon route stores an empty string rather than failing the
# whole report if neither is present, since the denial itself is still
# worth recording without a reason string). Exit code is not part of this
# hook's own contract in any documented sense that changes behavior; this
# script always exits 0 so it can never itself become a second point of
# failure for the (already-denied) tool call.
set -u

WORK_DIR="$(mktemp -d)" || exit 0 # can't even set up scratch space -- never block, never fail loudly, just skip the report
trap 'rm -rf "$WORK_DIR"' EXIT

cat > "$WORK_DIR/input.json"

# --- Extract tool_name / tool_input / reason -------------------------------
# Same "no jq dependency, python when available" posture as kaarne-guard-
# git.sh's own extraction. Three separate output files (tool name, reason,
# tool_input JSON) rather
# than trying to pack multiple values through one captured stdout stream --
# same "arbitrary bytes, no shell-quoting hazard" reasoning as kaarne-guard-
# git.sh's own command.txt extraction, just three of them instead of one.
if command -v python >/dev/null 2>&1; then
    python -c '
import json, sys
try:
    with open(sys.argv[1], "r", encoding="utf-8") as f:
        data = json.load(f)
except Exception:
    data = {}
tool_name = data.get("tool_name", "") or ""
reason = data.get("reason") or data.get("message") or ""
tool_input = data.get("tool_input", {})
try:
    tool_input_text = json.dumps(tool_input)
except Exception:
    tool_input_text = "{}"
with open(sys.argv[2], "w", encoding="utf-8", newline="") as f:
    f.write(str(tool_name).replace("\n", " "))
with open(sys.argv[3], "w", encoding="utf-8", newline="") as f:
    f.write(str(reason).replace("\n", " "))
with open(sys.argv[4], "w", encoding="utf-8", newline="") as f:
    f.write(tool_input_text)
' "$WORK_DIR/input.json" "$WORK_DIR/tool_name.txt" "$WORK_DIR/reason.txt" "$WORK_DIR/tool_input.json" 2>/dev/null
fi

TOOL_NAME=""
[ -f "$WORK_DIR/tool_name.txt" ] && TOOL_NAME="$(cat "$WORK_DIR/tool_name.txt")"
REASON=""
[ -f "$WORK_DIR/reason.txt" ] && REASON="$(cat "$WORK_DIR/reason.txt")"
if [ ! -f "$WORK_DIR/tool_input.json" ]; then
    printf '{}' > "$WORK_DIR/tool_input.json"
fi

# Nothing usable at all (python missing, or the JSON didn't parse) --
# there's no tool name to report against, so there's nothing honest to
# post. Fail silent, same as every other infra-failure path here.
if [ -z "$TOOL_NAME" ]; then
    exit 0
fi

# The KAARNE_ names only.
SESSION_ID="${KAARNE_AGENT_SESSION_ID:-}"
DAEMON_URL="${KAARNE_DAEMON_URL:-}"
DAEMON_TOKEN="${KAARNE_DAEMON_TOKEN:-}"
if [ -z "$SESSION_ID" ] || [ -z "$DAEMON_URL" ] || [ -z "$DAEMON_TOKEN" ]; then
    exit 0 # no identity/daemon coordinates to report through -- nothing to do
fi

if ! command -v curl >/dev/null 2>&1 || ! command -v python >/dev/null 2>&1; then
    exit 0
fi

TIMESTAMP="$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || true)"

PAYLOAD_FILE="$WORK_DIR/denial.json"
python -c '
import json, sys
session_id, tool_name, reason, timestamp = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
try:
    with open(sys.argv[6], "r", encoding="utf-8") as f:
        tool_input_text = f.read()
    tool_input = json.loads(tool_input_text) if tool_input_text else {}
except Exception:
    tool_input = {}
payload = {
    "sessionId": session_id,
    "toolName": tool_name,
    "toolInput": tool_input,
    "reason": reason,
    "timestamp": timestamp,
}
with open(sys.argv[5], "w", encoding="utf-8") as f:
    json.dump(payload, f)
' "$SESSION_ID" "$TOOL_NAME" "$REASON" "$TIMESTAMP" "$PAYLOAD_FILE" "$WORK_DIR/tool_input.json" 2>/dev/null

if [ -f "$PAYLOAD_FILE" ]; then
    curl -s -m 5 -X POST "${DAEMON_URL%/}/internal/permission-denials" \
        -H "Authorization: Bearer ${DAEMON_TOKEN}" \
        -H "X-Kaarne-Client-Build: hooks/kaarne-report-denial.sh" -H "X-Kaarne-Client-Protocol: 1" \
        -H "Content-Type: application/json" \
        --data-binary "@${PAYLOAD_FILE}" >/dev/null 2>&1 || true
fi

exit 0
