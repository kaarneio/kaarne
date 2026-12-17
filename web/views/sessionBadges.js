// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's row badges: ONE badge rule on the board. The session table
// row, the tree / Peek and the worker cards import it instead of
// re-deriving it.
//
// Two shapes of the same data:
//   sessionBadgeGroups(row, seen) -> { lead, title, status }, each an array that
//     may hold nulls — what updateSessionRow spreads into its cells: `lead`
//     before the title link, `title` right after it, `status` after the status
//     badge.
//   sessionBadges(row, seen)      -> the same nodes in that order, nulls dropped.
//
// What stays in the board file (it needs the board's own state): the "iteration
// N" lineage chip, the status badge itself, and the Delete buttons.

import { el, badge, fmtAgo, fmtDuration } from '../dom.js';
import { sessionStateKey, stateTone, stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { canResume } from './orchestratorResume.js';
import { codexPolicyHint } from './codexPolicy.js';
import { sleepSummary } from './wakeLog.js';
import { bindingBadgeText, bindingTitle } from './rolePolicyChoice.js';
import { roleHistoryHref } from './settings/rolePolicies.js'; // The Roles History deep link
import { apiResumeInfo, apiResumeNodes, harnessRetryInfo, leadDownInfo } from './apiResume.js';

// Client-local "have I opened this session since it last changed" check; `seen`
// is the board's sessionId -> updatedAt map (orchestratorBoard.js's markSeen).
export function isUnread(row, seen) {
  const last = seen[row.sessionId];
  return !last || (row.updatedAt && last < row.updatedAt);
}

// The Claude API-error badge's text. Healing classes (a wait may fix them)
// are amber; the rest need a human.
const HEALING_API_ERROR_CLASSES = new Set(['overloaded', 'server', 'network', 'rate_limit']);

function apiErrorLabel(error) {
  return `API error ${error.status > 0 ? error.status : error.class}`;
}

function apiErrorTitle(error) {
  const retries = error.harnessMaxRetries > 0 ? `; the harness retried ${error.harnessRetries}/${error.harnessMaxRetries}` : '';
  return `Model API error (${error.class}${error.status > 0 ? `, ${error.status}` : ''}) ended the last turn ${fmtAgo(error.timestamp)}${retries}: ${error.message}`;
}

function codexPolicyBadge(row) {
  const hint = codexPolicyHint(row);
  return hint ? el('span', { title: hint.title, class: 'orch-codex-policy' }, badge('neutral', hint.label)) : null;
}

// A running Codex row carries `pendingApproval`
// (null | {count, requests:[{requestId, kind, method, text, decisions}]}) while
// the harness waits on a human decision (GET /api/agent-sessions[/:id]);
// needsInput is true then too. One rule for the board card, the
// workers rail and the session header: "awaiting approval" (+ the count past
// one), the first request's text as the tooltip. Claude rows never carry the
// key, so this is null for them. Returns { label, title } or null.
export function pendingApprovalHint(row) {
  const pa = row?.pendingApproval;
  if (!pa || typeof pa !== 'object') return null;
  const requests = Array.isArray(pa.requests) ? pa.requests : [];
  const count = Number.isFinite(pa.count) && pa.count > 0 ? pa.count : requests.length || 1;
  const text = typeof requests[0]?.text === 'string' && requests[0].text ? requests[0].text : 'Codex is waiting for an approval';
  return { count, label: count > 1 ? `awaiting approval (${count})` : 'awaiting approval', title: text };
}

// The badge node (a warning badge in a span.orch-approval-badge), or null.
export function pendingApprovalBadge(row) {
  const hint = pendingApprovalHint(row);
  return hint ? el('span', { class: 'orch-approval-badge', title: hint.title }, badge('warning', hint.label)) : null;
}

// The session's binding names the policy revision it was FROZEN at -- this chip opens that
// role's History on that revision (workspace page, Agents panel, read-only). Null for a row with no resolved binding or no workspace.
export function bindingHistoryLink(row) {
  const b = row?.binding;
  const rev = Number(b?.policyRevision);
  if (!b || b.unresolved || !b.policyKey || !Number.isInteger(rev) || rev < 0 || !row.workspaceSlug) return null;
  return el('a', { class: 'chip orch-binding-history', href: roleHistoryHref(row.workspaceSlug, b.policyKey, rev),
    title: `Open ${b.policyKey} rev ${rev} in the role's revision history (read-only)`, 'aria-label': `Role history: ${b.policyKey} rev ${rev}` }, `rev ${rev}`);
}

// Which endpoint class the session runs on -- the words of the Settings > Endpoints card
// badge (API / Ambient / Local), read from the row: no `endpointId` = Ambient (the machine's own login);
// `endpointMetered` (the server's own Storage::endpoint_is_metered, the launch guard's rule) true = API, false = Local.
// A metered launch (binding.metered) adds the '$' glyph. A bound endpoint the server did not classify (a vanished row,
// an older binary) gets no chip unless the binding itself says metered -- never a guess. Returns
// { kind, label, title } or null.
export function sessionEndpointBadge(row) {
  if (!row) return null;
  const name = row.endpointLabel || row.endpointId || '';
  const grant = row.binding?.metered === true ? row.binding.meteredGrant : null;
  if (!row.endpointId) {
    return { kind: 'ambient', label: 'Ambient', title: "No endpoint override: the session uses the machine's own login." };
  }
  if (row.endpointMetered === true || grant) {
    return {
      kind: 'api', label: grant ? 'API $' : 'API',
      title: `Metered (API-billed) endpoint "${name}"` + (grant ? `; launched as a metered launch (grant: ${grant}).` : '.'),
    };
  }
  if (row.endpointMetered === false) {
    return { kind: 'local', label: 'Local', title: `Endpoint "${name}" runs without an API bill (a local model server).` };
  }
  return null;
}

// The chip node (the endpoint card's ep-badge classes), or null.
export function sessionEndpointChip(row) {
  const b = sessionEndpointBadge(row);
  return b ? el('span', { class: `chip ep-badge ep-badge-${b.kind} orch-endpoint-badge`, dataset: { endpointKind: b.kind }, title: b.title }, b.label) : null;
}

// The one-line row of the Cockpit tree prints two times as words: the row's last change and
// "now". clockWords(iso, now) is "14:07" on the day of `now` (the browser's own zone) and "Nov 17 14:07" on any other day;
// a missing or unreadable time is "—". DOM-free; `now` is injectable for tests.
const pad2 = (n) => String(n).padStart(2, '0');
const MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
export function clockWords(iso, now = Date.now()) {
  if (!iso) return '—';
  const ms = typeof iso === 'string' ? Date.parse(iso) : NaN;
  if (!Number.isFinite(ms)) return '—';
  const d = new Date(ms);
  const today = new Date(now);
  const hm = `${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
  const sameDay = d.getFullYear() === today.getFullYear() && d.getMonth() === today.getMonth() && d.getDate() === today.getDate();
  return sameDay ? hm : `${MONTHS[d.getMonth()]} ${d.getDate()} ${hm}`;
}

// The orchestrator tool under the server key mcp__kaarne__ (the old MCP key is not read).
const ORCHESTRATOR_TOOL = /^mcp__kaarne__orchestrator$/;
const isOrchestratorWait = (call) => ORCHESTRATOR_TOOL.test(call?.name ?? '') && /"action"\s*:\s*"wait"/.test(call.inputPreview ?? '');
const isReport = (call) => /"action"\s*:\s*"report"/.test(call?.inputPreview ?? '');

// The row's "now" column, in words: what the session does at this moment, from the fields the
// board row carries (status, sleptAt, exitCode, reportSeq, waiting, lastToolCall, inToolForSec). One string, never a node.
export function sessionNowWords(row, now = Date.now()) {
  const key = sessionStateKey(row);
  const call = row?.lastToolCall ?? null;
  if (key === 'sleeping') return row.sleptAt ? `asleep since ${clockWords(row.sleptAt, now)}` : 'asleep';
  if (key === 'stopped') return `stopped ${clockWords(row.closedAt ?? row.updatedAt, now)}${row.reportSeq ? ` · after report #${row.reportSeq}` : ''}`;
  if (key === 'done' || key === 'failed') {
    const code = typeof row.exitCode === 'number' ? ` · exit code ${row.exitCode}` : '';
    return `exited ${clockWords(row.closedAt ?? row.updatedAt, now)}${code}`;
  }
  if (row?.waiting?.since) return `waiting since ${clockWords(row.waiting.since, now)}`;
  if (!call) return 'no tool call yet';
  if (!call.endedAt) {
    if (isOrchestratorWait(call)) return `waiting since ${clockWords(call.startedAt, now)}`;
    const sec = row.inToolForSec ?? (call.startedAt ? Math.max(0, (now - Date.parse(call.startedAt)) / 1000) : null);
    return Number.isFinite(sec) ? `in ${call.name} for ${fmtDuration(sec)}` : `in ${call.name}`;
  }
  return isReport(call) ? `reported ${clockWords(call.endedAt, now)}` : `last call ${call.name} ${clockWords(call.endedAt, now)}`;
}

// `stateWordShown`: the caller draws the row's state word itself (the board's status badge), so the idle chip would say it twice.
// `oneLine` (the Cockpit tree's one-line row): the row draws the role, the state word and "now" as columns of their own, so
// the badges that said them (the role binding, the sleep badge, "waiting", "in <tool> for N") are left out; every other flag stays.
export function sessionBadgeGroups(row, seen = {}, { stateWordShown = false, oneLine = false } = {}) {
  if (oneLine) stateWordShown = true;
  const unread = isUnread(row, seen);
  return {
    lead: [
      unread ? el('span', { class: 'orch-unread-dot', title: 'Updated since you last opened it', 'aria-hidden': 'true' }) : null,
    ],
    title: [
      // The word "idle" is one state of the one mapping (ui/sessionStateWords.js): between two turns and waiting for its
      // lead. A user's own session that waits for the user reads "needs you" in the status badge, not "idle".
      // "idle", not "needs input" -- same wording as orchbar.js's
      // statusChip: needsInput can't tell a genuine open question apart
      // from a turn that just finished, so the label shouldn't claim it can.
      // A pending Codex approval says why it needs you, so it replaces the
      // generic idle badge.
      pendingApprovalBadge(row) ?? (!stateWordShown && sessionStateKey(row) === 'idle' ? el('span', { class: 'orch-needs-input-badge' }, badge(stateTone('idle'), stateWord('idle'))) : null),
      // Only ever rendered when the "Show quick-chat sessions" toggle is
      // on (the default view excludes these -- see render()'s own
      // includeQuick filtering) -- makes clear WHY a row is showing up
      // here that normally wouldn't.
      row.isQuick ? badge('neutral', 'quick') : null,
      // The roster profile that
      // launched this session, null for an ad-hoc/raw-args launch.
      // The binding it actually runs under ("verifier ·
      // codex"), label and revisions in the tooltip; the plain role label
      // for a row the server reported no binding for.
      bindingBadgeText(row) && !oneLine
        ? el('span', { class: 'orch-role-binding', title: bindingTitle(row) }, badge(row.binding?.unresolved ? 'warning' : 'neutral', bindingBadgeText(row)))
        : null,
      bindingHistoryLink(row),
      // API / Ambient / Local, '$' on a metered launch. The one-line row leaves out "Ambient" (no endpoint
      // override: the machine's own login, true of nearly every row), so a chip there always says something
      oneLine && sessionEndpointBadge(row)?.kind === 'ambient' ? null : sessionEndpointChip(row),
    ],
    status: [
      // A SLEEPING row (the status badge says "sleeping"): when it slept and how many wake events
      // wait for it (`sleptAt`, `readyEventCount`, AgentSessionJson.cpp). Shown beside the badge, not instead of it.
      row.status === 'sleeping' && !oneLine
        ? el('span', { class: 'orch-sleep-badge', title: sleepSummary(row) },
            badge('neutral', row.readyEventCount > 0 ? `${row.readyEventCount} ready` : 'asleep'))
        : null,
      // Session resume plan — nothing live behind this
      // row (a restart-orphaned "running" row, or a plain closed one
      // that still has Claude's own conversation to pick back up).
      // Navigates into the session rather than resuming inline here —
      // the resume affordance (and its success feedback) already lives
      // there, no reason to duplicate it.
      canResume(row) && row.status !== 'sleeping' // a sleeper is waiting for its wake, not orphaned
        ? el('a', { class: 'orch-resumable-badge', href: `#/orchestrator/${encodeURIComponent(row.sessionId)}` }, badge('info', 'resumable'))
        : null,
      // A "running" row whose owning runner has
      // gone quiet (RunnerStore's own heartbeat-staleness check,
      // ApiRoutes.cpp). Deliberately NOT the same badge as `resumable`
      // above: clicking into a runner-owned session offers no local
      // --resume affordance (its repo checkout typically isn't even on
      // this machine) — this is honest uncertainty, not an action.
      row.runnerStale
        ? el('span', { title: "This session's runner hasn't checked in recently — its real status is unknown." }, badge('warning', 'runner offline'))
        : null,
      // The same "waiting by
      // design vs. wedged" signal orchestratorBar.js's statusChip() shows
      // in the compact rail, mirrored here on the fuller board row.
      // row.waiting ({since, deadline}) comes straight off GET
      // /api/agent-sessions' own wait_status_json (ApiRoutes.cpp) — null
      // whenever this session has no open orchestrator(wait) window right
      // now, so this never shows for an ordinary running/tool-call turn.
      row.status === 'running' && row.waiting && !oneLine
        ? el('span', {
            title: `In orchestrator(wait) since ${fmtAgo(row.waiting.since)} — deadline ${fmtAgo(row.waiting.deadline)}`,
          }, badge('info', 'waiting'))
        : null,
      // `row.lastToolCall` / `row.inToolForSec` — same fields GET /api/agent-sessions carries
      // (ApiRoutes.cpp, AgentSessionToolCall.cpp), mirrored here next to
      // the `waiting` badge above. Only shown while the call is still
      // open (`endedAt` null) — independent of `waiting`: a session can
      // be mid-tool-call without ever having entered orchestrator(wait).
      row.status === 'running' && row.lastToolCall && !row.lastToolCall.endedAt && row.inToolForSec != null && !oneLine
        ? el('span', {
            title: row.lastToolCall.inputPreview ? `${row.lastToolCall.name}: ${row.lastToolCall.inputPreview}` : row.lastToolCall.name,
          }, badge('info', `in ${row.lastToolCall.name} for ${fmtDuration(row.inToolForSec)}`))
        : null,
      // `row.stuckHint` is a human-readable string or
      // null (AgentSessionToolCall.cpp's stuck_hint_json); shown as its
      // own warning badge so it doesn't get lost inside the tool-call
      // badge above (a call can be long-running but NOT past the stuck
      // threshold, and stuckHint can fire from the orchestrator(wait)
      // deadline path even with no open tool call at all).
      row.stuckHint
        ? el('span', { title: row.stuckHint }, badge('warning', 'stuck?'))
        : null,
      // `row.lastInterrupt`
      // ({by, at, message} or null) is the last lead interrupt
      // (orchestrator send interrupt=true, local or proxied through the
      // daemon) GET /api/agent-sessions carries (ApiRoutes.cpp, merged next
      // to `waiting` from the daemon's registry). Shown on ANY row, same
      // nullable-badge convention as stuckHint: a session can be
      // interrupted and then exit, and who stopped it is still worth seeing.
      row.lastInterrupt
        ? el('span', {
            title: `Interrupted by ${row.lastInterrupt.by} ${fmtAgo(row.lastInterrupt.at)}: ${row.lastInterrupt.message}`,
          }, badge('warning', 'interrupted'))
        : null,
      // `row.gitConfigDriftHint` is a human-readable string or null
      // (AgentSessionJson.cpp's batch_git_config_drift_notifications),
      // exactly the same nullable-string-badge shape as `stuckHint` right
      // above: the board-row half of the shared .git/config write
      // detector, which otherwise lands ONLY as a rail notification. Shown on ANY row (not gated to
      // `status === 'running'` the way `waiting`/`lastToolCall` are) —
      // the attributed session may have already exited by the time this
      // row next renders, and the drift is still worth flagging.
      row.gitConfigDriftHint
        ? el('span', { title: row.gitConfigDriftHint }, badge('warning', 'git config drift'))
        : null,
      // `row.deniedByClassifier`
      // / `row.lastDenial` come straight off GET /api/agent-sessions'
      // shared row shape (AgentSessionJson.cpp's own
      // batch_permission_denial_summaries), same nullable-badge convention
      // as stuckHint/gitConfigDriftHint above. Shown on ANY row (not
      // status-gated) — a session can be denied a tool call, then finish
      // or exit, and the denial is still worth surfacing; without this
      // badge only a Lead reading transcript prose would discover it at all.
      row.deniedByClassifier && row.lastDenial
        ? el('span', {
            title: `${row.lastDenial.toolName} denied ${fmtAgo(row.lastDenial.timestamp)}` +
              (row.lastDenial.reason ? `: ${row.lastDenial.reason}` : '') +
              (row.denialCount > 1 ? ` (${row.denialCount} total)` : ''),
          }, badge('warning', `denied by classifier${row.denialCount > 1 ? ` (${row.denialCount})` : ''}`))
        : null,
      // `row.lastHarnessError` is the
      // provider's own (redacted) message for the Codex turn that failed
      // ({message, turnId, timestamp}; null once a later turn completed or
      // for any non-Codex row). Without it a failed Codex turn would look like
      // a silent running session.
      row.lastHarnessError && !row.lastHarnessError.class
        ? el('span', {
            title: `Codex turn failed ${fmtAgo(row.lastHarnessError.timestamp)}: ${row.lastHarnessError.message}`,
          }, badge('critical', 'codex turn failed'))
        : null,
      // A CLAUDE row's
      // `lastHarnessError` carries a `class` ({message, class, status,
      // harnessRetries, harnessMaxRetries, timestamp}): the model API error the
      // harness gave up on at the end of the last turn, null once a later turn
      // completed. A class that heals by waiting (overloaded / server /
      // network / rate_limit) is a warning; one that needs a human (auth,
      // usage_cap, bad_request, unknown) is critical.
      // While the daemon's auto-resume has an episode on the row (`apiResume.state`: scheduled / resuming /
      // gave_up / needs_owner) ONE badge says where it stands (views/apiResume.js) and replaces this plain one; a gave_up row
      // adds a "Resume now" button. `harnessRetrying` is the grey "harness retrying n/m" while the harness's api_retry lines
      // arrive (nothing has failed yet), and a child of a down lead carries `leadDown` (the grey chip further down).
      ...(apiResumeInfo(row) ? apiResumeNodes(row) : [
        row.lastHarnessError && row.lastHarnessError.class
          ? el('span', {
              title: apiErrorTitle(row.lastHarnessError),
            }, badge(HEALING_API_ERROR_CLASSES.has(row.lastHarnessError.class) ? 'warning' : 'critical', apiErrorLabel(row.lastHarnessError)))
          : null,
      ]),
      harnessRetryInfo(row)
        ? el('span', { class: 'orch-harness-retrying', 'data-harness-retrying': '1', title: harnessRetryInfo(row).title }, badge('neutral', harnessRetryInfo(row).label))
        : null,
      leadDownInfo(row)
        ? el('span', { class: 'orch-lead-down', 'data-lead-down': '1', title: leadDownInfo(row).title }, badge('neutral', leadDownInfo(row).label))
        : null,
      // The effective Codex approval
      // policy + sandbox + CLI version (`row.codexPolicy`, codex rows only;
      // codexPolicyHint() is null for every Claude row, so those cards are
      // unchanged). Not status-gated: an exited session shows what it ran with.
      codexPolicyBadge(row),
      // `row.messageNotActedOn`
      // (AgentSessionJson.cpp's apply_unacked_inbound): a message you or a
      // lead sent this session arrived inside its `wait` result and was
      // re-delivered the maximum number of times without the session
      // acknowledging it (report / work update / reply / orchestrator ack).
      // Shown on ANY row, same nullable-badge convention as above.
      row.messageNotActedOn
        ? el('span', {
            title: `${row.unackedMessageCount} message(s) delivered inside orchestrator wait were not acknowledged ` +
              '(no report, work update, reply or ack) after repeated re-delivery',
          }, badge('warning', 'message not acted on'))
        : null,
      // `row.mailboxQueued` is this session's own ready+delayed mailbox
      // count (ApiRoutes.cpp's board list route, batched via
      // Storage::mailbox_stats — see that route's own comment for why
      // `dead` isn't counted here). Shown for ANY row, not just `running`
      // ones: a message can sit queued for a session that already exited.
      // Only rendered when non-zero, same "don't show a
      // badge for nothing" convention every other badge on this row follows.
      row.mailboxQueued > 0
        ? el('span', { title: `${row.mailboxQueued} message${row.mailboxQueued === 1 ? '' : 's'} queued in this session's mailbox` },
            badge('neutral', `queued ${row.mailboxQueued}`))
        : null,
    ],
  };
}

export function sessionBadges(row, seen = {}) {
  const g = sessionBadgeGroups(row, seen);
  return [...g.lead, ...g.title, ...g.status].filter(Boolean);
}
