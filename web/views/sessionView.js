// SPDX-License-Identifier: AGPL-3.0-or-later
// The in-shell agent
// session page's body on the panel kit (web/ui/panelLayout.js +
// web/ui/panels.js). orchestratorSession.js keeps the route shell (row
// fetch, workspace guard, crumbs, the sibling tab strip, the
// "Open in Kaarne window" button) and hands the rest to mountSessionView().
//
// Layout, top to bottom (style.css's .session-layout.session-view):
//   header   — title row + sub line + tab strip, or ONE line
//              (title · work item · N turns · chevron) when collapsed
//   panels   — transcript, build & logs, tool calls, evidence (only when the
//              session's report filed/attached something); each expanded /
//              collapsed / hidden, persisted per browser and per surface under
//              kaarne.sessionView.layout.v1.<surface>
//   roster   — the harness sub-agent roster, directly above the dock
//   dock     — div.session-dock: the panel toolbar (vertical, at the
//              composer's left) and the composer slot OR the
//              resume panel. The toolbar is NOT inside the composer form, so
//              it survives an exited/resumable session.
//
// Rules that hold in every panel state:
//   - the transcript pane exists from mount on, whatever the stored layout
//     says, and only teardown stops it: the composer's idle/mid-turn state,
//     context gauge and permission gate come from its callbacks;
//   - the tool-call poll keeps running (it feeds the transcript's inline
//     annotations); the table itself is built only while that panel is open;
//   - the build-job LIST poll keeps running; the build TAIL (the live log
//     stream) runs only while the build panel is expanded and a job runs.
//
// Live badges (the pure rules are in
// sessionActivity.js): a hidden or collapsed panel signals activity on its
// toolbar button and header — Build pulses while a job is queued/running and
// shows a red count for failures not yet seen; Transcript goes critical while
// a permission request awaits approval and shows a dot for a turn that
// finished unseen; Report evidence shows a dot when the latest report filed
// something new. Opening (expanding) a panel clears its badge and stamps it
// seen (localStorage, seenMap). BADGE ONLY: a panel never changes the layout by
// itself — nothing here ever expands or un-hides a panel.
//
// Child agents (the pure rules and
// the strip/tree are in sessionChildren.js): a session with descendants gets a
// bottom row under the composer — one line of chips, one per descendant, with
// the counts and "+N" — and a `children` panel (hidden by default, never opened
// by itself) holding the indented tree. A session WITHOUT descendants has
// neither: no row, no panel, no toolbar button. The descendants come from
// GET /api/agent-sessions?under=<id>&wholeLineage=1 every 5 s while the
// document is visible; a leaf page re-probes slowly (every 6th tick), and the
// pop-out probes once at mount and polls only if it found descendants.

import { api as defaultApi, friendlyMessage } from '../api.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { scopeChipForRoute } from '../ui/scopeChip.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, scopeLabel, badge, fmtAgo, fmtCaseProgress } from '../dom.js';
import { dataTable } from '../ui/list.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';
import { createPanelLayout } from '../ui/panelLayout.js';
import { panelHost } from '../ui/panels.js';
import { mountTranscriptPane, renderAgentRoster } from './orchestratorTranscript.js';
import { createFileLinkResolver } from '../render/fileLinks.js';
import { viewLink, viewRef } from '../ui/viewerLink.js'; // The one door to the content viewer
import { mountComposer } from './orchestratorComposer.js';
import { mountResumeAffordance, canResume } from './orchestratorResume.js';
import { isSleeping, sleepSummary, wakeButton, wakeLogSummary, wakeLogTable, fetchWakeLog } from './wakeLog.js';
import { pendingApprovalBadge } from './sessionBadges.js';
import { sessionEndpointChip } from './sessionBadges.js'; // API / Ambient / Local in the title row
import { createApprovalsHost } from './approvalActions.js';
import * as sessionStore from '../sessionStore.js';
import { streamBuildJobLog } from './buildJobLog.js';
import { seenMap, readKey } from '../ui/prefs.js';
import { buildBadge, transcriptBadge, evidenceBadge, reportSeq, latestFailedStamp } from './sessionActivity.js';
import { collapseLineages } from './sessionTree.js';
import { stateTone, stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { gitPanel } from './sessionGit.js';
import { permissionFamiliesFor } from '../lib/permissionFamilies.js';
import { childStrip, childTree, childrenBadge, countChildren, countsText, CHILD_REPORT_SEEN_KEY } from './sessionChildren.js';

export const SESSION_VIEW_LAYOUT_KEY_PREFIX = 'kaarne.sessionView.layout.v1.';
// last-seen stamps for the toolbar badges, ONE seenMap for the
// whole browser keyed `<sessionId>:<panel>` (build -> newest failed job's
// finishedAt seen; evidence -> the report signature seen).
export const SESSION_VIEW_SEEN_KEY = 'kaarne.sessionView.seen.v1';

const POLL_MS = 5000;
// A session with no descendants re-asks every this-many ticks (30 s).
const LEAF_PROBE_TICKS = 6;
const CHILDREN_LIMIT = 200;
// A view whose node has left the document for this many consecutive poll
// ticks tears itself down (see orphanCheck below).
const ORPHAN_TICKS = 2;

// --- tool calls (moved from orchestratorSession.js) --
//
// GET /api/agent-sessions/:id/tool-calls, newest first. The same rows feed
// the transcript's inline per-tool-call annotations —
// one fetch, one poll, never a second one. Inside a panel
// the table sits in its own bounded scroll
// region (.tool-call-timeline-scroll) and the panel body scrolls, so a
// 500-row table can never grow the page.
const TOOL_CALL_BADGE_STATUS = { success: 'good', error: 'critical', pending: 'info' };
const TOOL_CALL_TIMELINE_DEFAULT_LIMIT = 200;
const TOOL_CALL_TIMELINE_MAX_LIMIT = 500; // mirrors ApiRoutes.cpp's own k_max_limit

// Unsent text of a composer that was swapped for the Resume panel, by session id: the view the
// resume re-opens hands it to its new composer (a session id is one view's draft at a time).
const carriedDrafts = new Map();

// Does `harnessKey`'s row in GET /api/harnesses (web/api.js:3076) list the `images` capability? An unknown harness, or a
// list that could not be read, answers true: the server refuses an image it cannot take, this only saves the round trip.
export function harnessSupportsImages(harnesses, harnessKey) {
  const key = String(harnessKey ?? '').trim().toLowerCase().replace(/-/g, '_');
  if (!key || !Array.isArray(harnesses)) return true;
  const h = harnesses.find((x) => String(x?.key ?? '').toLowerCase() === key);
  if (!h || !Array.isArray(h.capabilities)) return true;
  return h.capabilities.includes('images');
}

// AgentFS's own CLI style: "50ms"/"1.2s", "--" for a still-pending call.
function fmtToolCallDuration(ms) {
  if (ms == null) return '--';
  if (ms < 1000) return `${ms}ms`;
  return `${(ms / 1000).toFixed(ms < 10000 ? 1 : 0)}s`;
}

// The collapsed card's old one-line summary, minus its "Tool calls ·"
// prefix (the panel title already says it): "200+ calls · last: Bash
// success 3s ago".
export function toolCallSummary(rows, limit) {
  const last = rows[0] ?? null;
  const countLabel = rows.length === limit ? `${rows.length}+` : String(rows.length);
  const counted = `${countLabel} call${rows.length === 1 ? '' : 's'}`;
  return last ? `${counted} · last: ${last.name} ${last.status} ${fmtAgo(last.startedAt)}` : counted;
}

function toolCallTable(rows, limit, onLoadOlder) {
  if (rows.length === 0) return [el('p', { class: 'muted' }, 'No tool calls recorded yet.')];
  const canLoadOlder = rows.length === limit && limit < TOOL_CALL_TIMELINE_MAX_LIMIT;
  return [
    el('div', { class: 'tool-call-timeline-scroll' },
      el('table', { class: 'tool-call-timeline-table' },
        el('thead', {}, el('tr', {},
          el('th', {}, 'Tool'), el('th', {}, 'Status'), el('th', {}, 'Duration'), el('th', {}, 'Started'))),
        el('tbody', {}, rows.map((r) => el('tr', {},
          el('td', { class: 'mono' }, r.name),
          el('td', {}, badge(TOOL_CALL_BADGE_STATUS[r.status] ?? 'neutral', r.status)),
          el('td', { class: 'mono' }, fmtToolCallDuration(r.durationMs)),
          el('td', { title: r.startedAt ?? '' }, fmtAgo(r.startedAt))))))),
    canLoadOlder ? el('button', { class: 'btn btn-small', type: 'button', onclick: onLoadOlder }, 'Load older') : null,
  ];
}

// --- build jobs (moved from orchestratorSession.js) --
const BUILD_JOB_LIST_LIMIT = 20;

function isBuildJobLive(status) {
  return status === 'queued' || status === 'running';
}

function buildJobStatusBadge(status) {
  if (status === 'running') return badge('good', 'running');
  if (status === 'queued') return badge('info', 'queued');
  if (status === 'succeeded') return badge('good', 'succeeded');
  if (status === 'failed') return badge('critical', 'failed');
  if (status === 'orphaned') return badge('warning', 'orphaned');
  return badge('neutral', status); // 'cancelled', or anything future
}

function buildJobCancelButton(api, job, onCancelled) {
  if (!isBuildJobLive(job.status)) return null;
  const btn = el('button', { class: 'btn btn-small btn-danger', type: 'button', title: 'Cancel this build job' }, 'Cancel');
  btn.addEventListener('click', async (ev) => {
    ev.preventDefault();
    btn.disabled = true;
    btn.textContent = 'Cancelling…';
    try {
      await api.post(`/api/build-jobs/${encodeURIComponent(job.jobId)}/cancel`, {});
      notify('Build job cancelled.', { variant: 'success', id: 'build-cancel' }); // UX-NOTICES
      onCancelled();
    } catch (e) {
      notify(`Could not cancel the build job: ${friendlyMessage(e)}`, { variant: 'error', id: 'build-cancel' }); // UX-NOTICES
      btn.textContent = 'Failed';
      btn.title = friendlyMessage(e);
      btn.disabled = false;
    }
  });
  return btn;
}

function buildJobsTable(api, jobs, onCancelled) {
  return dataTable({
    columns: [
      { label: 'Action', render: (j) => j.action },
      // A queued job says WHY it waits.
      { label: 'Status', render: (j) => (j.status === 'queued'
        ? [buildJobStatusBadge(j.status), j.queueReason ? el('span', { class: 'muted' }, ` ${j.queueReason}`) : ` #${j.queuePosition}`]
        : [buildJobStatusBadge(j.status), fmtCaseProgress(j) ? el('span', { class: 'muted mono' }, ` ${fmtCaseProgress(j)}`) : null]) },
      { label: 'Verdict', render: (j) => j.verdict ?? '—' },
      { label: 'Started', render: (j) => (j.startedAt ? fmtAgo(j.startedAt) : '–') },
      { label: 'Finished', render: (j) => (j.finishedAt ? fmtAgo(j.finishedAt) : '–') },
      { label: '', render: (j) => buildJobCancelButton(api, j, onCancelled) },
    ],
    rows: jobs,
    emptyText: 'No build jobs for this session yet.',
  });
}

// The build panel's header summary: the running job's action and case
// progress, else how many jobs the (bounded) list holds.
export function buildJobsSummary(jobs) {
  const running = jobs.find((j) => j.status === 'running') ?? null;
  if (running) return `${running.action} ${fmtCaseProgress(running) || 'running'}`;
  return `${jobs.length} job${jobs.length === 1 ? '' : 's'}`;
}

// `tailState` ({ stream, jobId }) lets a list refresh notice "the running
// job changed" (or "nothing runs anymore") and switch the ONE log stream,
// never running two at once (streamBuildJobLog).
// The stream exists only while the build panel is EXPANDED
// (`panelState`) and a job runs — collapsing or hiding the panel stops it
// (and empties the tail slot), expanding it again starts it { fromTail:true }
// so a log that grew meanwhile is not replayed from byte 0.
export function syncBuildJobTail(jobs, tailState, tailSlot, streamLog, panelState = 'expanded') {
  const liveJob = panelState === 'expanded' ? (jobs.find((j) => j.status === 'running') ?? null) : null;
  if (liveJob?.jobId === tailState.jobId) return;
  if (tailState.stream) {
    tailState.stream.stop();
    tailState.stream = null;
  }
  tailState.jobId = liveJob?.jobId ?? null;
  if (!liveJob) {
    replace(tailSlot, []);
    return;
  }
  const tailPre = el('pre', { class: 'build-job-tail' });
  replace(tailSlot, el('h3', {}, `Live output — ${liveJob.action}`), tailPre);
  tailState.stream = streamLog(liveJob.jobId, tailPre, { fromTail: true, logPath: liveJob.logPath });
}

// --- report evidence (moved from orchestratorSession.js) --
// Each path opens in the content viewer (a file as its content, a folder as its listing), with
// the whole evidence list as the viewer's set (‹ ›) — the old file:/// anchors were dead links (a browser blocks them, the
// desktop shell denies the new window). Built by ui/viewerLink.js, the one helper every entry point shares.

// null when the session's latest report filed/attached nothing (or there is
// no report) — then the evidence panel is not registered at all, the same
// condition under which the old evidence card did not render.
export function reportEvidenceBody(row) {
  const filed = Array.isArray(row.filed) ? row.filed : [];
  const evidence = Array.isArray(row.evidence) ? row.evidence : [];
  if (filed.length === 0 && evidence.length === 0) return null;
  const evidenceRefs = evidence.map((path) => viewRef(path));
  const evidenceSet = evidenceRefs.filter(Boolean);
  return [
    filed.length
      ? el('div', {},
          el('div', { class: 'muted' }, 'Filed'),
          el('div', { class: 'chip-row' }, filed.map((id) => badge('neutral', id))))
      : null,
    evidence.length
      ? el('div', {},
          el('div', { class: 'muted' }, 'Evidence'),
          el('ul', {}, evidence.map((path, i) => el('li', {},
            viewLink(path, path, { set: evidenceSet, index: evidenceSet.indexOf(evidenceRefs[i]), className: 'mono', title: 'View in Kaarne' })
              ?? el('span', { class: 'mono' }, path)))))
      : null,
  ].filter(Boolean);
}

// --- layout ----------------------------------------------------------------

function readStorage(key) {
  try { return readKey(key); } catch { return null; }
}

// Per-surface defaults (one layout per
// surface, each under its own storage key). 'page' is the in-shell session
// page; 'popout' is the chromeless "Open in Kaarne window" window (a 520x900
// default, 360x480 minimum desktop window), lean by default: the transcript is
// the only panel shown, the header is one line and the toolbar is horizontal
// (icon-only below 480 px width — style.css's SESSION-VIEW-POPOUT block). An
// unknown surface takes the page's defaults.
export const SURFACE_DEFAULTS = {
  page: {
    panels: { transcript: 'expanded', build: 'collapsed', tools: 'collapsed', git: 'hidden', evidence: 'collapsed', children: 'hidden', wake: 'collapsed' },
    headerCollapsed: false,
    toolbar: 'vertical',
  },
  popout: {
    panels: { transcript: 'expanded', build: 'hidden', tools: 'hidden', git: 'hidden', evidence: 'hidden', children: 'hidden', wake: 'hidden' },
    headerCollapsed: true,
    toolbar: 'horizontal',
  },
};

export function surfaceDefaults(surface) {
  return SURFACE_DEFAULTS[surface] ?? SURFACE_DEFAULTS.page;
}

// All seven ids are always part of the layout, even when this session has no
// evidence or children panel: the layout is shared by every session on the surface, and
// an id missing from the layout would drop its stored state on the next save.
export function createSessionLayout(surface = 'page') {
  const defaults = surfaceDefaults(surface);
  const storageKey = SESSION_VIEW_LAYOUT_KEY_PREFIX + surface;
  const hadStoredLayout = readStorage(storageKey) != null;
  const layout = createPanelLayout({
    storageKey,
    panels: [
      { id: 'transcript', defaultState: defaults.panels.transcript, defaultWeight: 2 },
      { id: 'build', defaultState: defaults.panels.build },
      { id: 'tools', defaultState: defaults.panels.tools },
      { id: 'git', defaultState: defaults.panels.git },
      { id: 'evidence', defaultState: defaults.panels.evidence },
      { id: 'children', defaultState: defaults.panels.children },
      { id: 'wake', defaultState: defaults.panels.wake },
    ],
  });
  // The panel kit has no header default of its own: a surface that starts
  // with a collapsed header seeds it once, with the browser's first layout.
  if (!hadStoredLayout && defaults.headerCollapsed) layout.setHeaderCollapsed(true);
  return layout;
}

// --- the view ----------------------------------------------------------------

// mountSessionView(container, { row, ctx, surface, tabs, titleActions, deps })
//   row          — the by-id session row (GET /api/agent-sessions/:id)
//   ctx          — the route ctx (state.me / state.workspace, refresh)
//   surface      — layout surface: 'page' (default) or 'popout' (the
//                  chromeless window, orchestratorStandalone.js; lean defaults)
//   tabs         — the sibling tab strip node or null
//   titleActions — nodes for the title row's right side ("Open in window")
//   deps         — test seam: { api, mountTranscriptPane, renderAgentRoster,
//                  mountComposer, mountResumeAffordance, canResume,
//                  streamBuildJobLog }
// Returns teardown() (idempotent): stops the pane, both poll timers and the
// build tail stream. teardown.ready resolves once the composer (or resume
// panel) is mounted.
export function mountSessionView(container, { row, ctx, surface = 'page', tabs = null, titleActions = [], deps = {} } = {}) {
  const api = deps.api ?? defaultApi;
  const mountPane = deps.mountTranscriptPane ?? mountTranscriptPane;
  const renderRoster = deps.renderAgentRoster ?? renderAgentRoster;
  const mountComposerFn = deps.mountComposer ?? mountComposer;
  const mountResume = deps.mountResumeAffordance ?? mountResumeAffordance;
  const canResumeFn = deps.canResume ?? canResume;
  const streamLog = deps.streamBuildJobLog ?? streamBuildJobLog;
  // The header's "awaiting approval" badge follows the dashboard's
  // ONE session poll (sessionStore), not a poll of its own.
  const subscribeRows = deps.subscribeRows ?? sessionStore.subscribe;

  const sessionId = row.sessionId;
  // The session's OWN workspace: under scope "all" state.workspace is only the one the user came from.
  const workspace = row.workspaceSlug ?? ctx.state?.workspace;
  const workItemLabel = row.origin ? (row.origin.title || row.origin.id) : 'Ad-hoc';
  const title = row.title || row.sessionId;
  let stopped = false;

  const layout = createSessionLayout(surface);

  // --- header: full, or one line ------------------------------------------------
  const turnsFull = el('span', { class: 'session-turns' }, '0 turns');
  const turnsLine = el('span', { class: 'session-turns' }, '0 turns');
  const headerChevron = el('span', { class: 'session-header-chevron', 'aria-hidden': 'true' }, '▾');
  const headerToggle = el('button', { class: 'session-header-toggle', type: 'button' }, headerChevron);
  headerToggle.addEventListener('click', () => layout.setHeaderCollapsed(!layout.headerCollapsed()));
  const fullActions = el('div', { class: 'session-header-actions' }, ...titleActions);
  // The "awaiting approval" badge of a Codex row (pendingApproval), in the title row and in the one-line header.
  const approvalFull = el('span', { class: 'session-header-approval' });
  const approvalLine = el('span', { class: 'session-header-approval' });
  // What it asks and the Accept / Accept for session / Decline buttons, under the
  // header whether it is full or one line and whether or not the transcript pane is open (an
  // admin only; a Claude row, or one with nothing pending, draws nothing).
  const approvals = createApprovalsHost({ api, isAdmin: () => Boolean(ctx.state?.me?.isAdmin) });
  const approvalsSlot = el('div', { class: 'session-header-approvals' }, approvals.node);
  function paintApproval(r) {
    replace(approvalFull, pendingApprovalBadge(r));
    replace(approvalLine, pendingApprovalBadge(r));
    approvalsSlot.hidden = approvals.paint([r]) === 0;
  }
  paintApproval(row);
  const headerFull = el('div', { class: 'session-header-full' },
    el('div', { class: 'page-title-row' }, el('h1', { class: 'page-title' }, title), approvalFull, sessionEndpointChip(row), scopeChipForRoute(ctx), fullActions),
    el('p', { class: 'page-sub mono' }, workItemLabel, ' · ', scopeLabel(workspace, row.repo?.repoKey), ' · ', turnsFull),
    tabs);
  const headerLine = el('div', { class: 'session-header-line' },
    el('span', { class: 'session-header-line-text', title },
      el('strong', {}, title), approvalLine, ' · ', workItemLabel, ' · ', turnsLine));
  const header = el('div', { class: 'session-header' }, headerFull, headerLine, approvalsSlot);

  function paintHeader() {
    const collapsed = layout.headerCollapsed();
    header.dataset.collapsed = collapsed ? 'true' : 'false';
    headerFull.hidden = collapsed;
    headerLine.hidden = !collapsed;
    (collapsed ? headerLine : fullActions).append(headerToggle);
    headerToggle.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
    const label = collapsed ? 'Expand the session header' : 'Collapse the session header to one line';
    headerToggle.setAttribute('aria-label', label);
    headerToggle.title = label;
    headerChevron.textContent = collapsed ? '▸' : '▾';
  }
  function setTurns(text) {
    turnsFull.textContent = text;
    turnsLine.textContent = text;
  }

  // --- the transcript pane: created now, whatever the panel state is -----------
  // The pane's scroll container is this .transcript-card (the pane listens
  // for 'scroll' on it); the transcript panel's body only hosts it.
  // It is a scroll region, not a card — the
  // .card class it carried was neutralised by SESSION-VIEW's border: 0 and is
  // gone, so the card system (cards-v3 on the view node, below) never paints
  // it; the tool-call blocks inside are the cards.
  const transcriptCard = el('div', { class: 'transcript-card' });
  const agentRosterSlot = el('div', { class: 'agent-roster' });
  const composerSlot = el('div', { class: 'card composer-card' });

  let needsInput = row.needsInput;
  // The composer mounts after an /api/endpoints fetch, but the pane streams
  // from mount on — buffer the latest usage / permission state and replay it
  // once the composer exists (unchanged from the pre-panel page).
  let composerApi = null;
  let swapping = false;
  let closedSeen = false; // the stream said session-closed (possibly before the composer finished mounting)
  let lastUsage = null;
  let lastPermissionPending = false;
  let lastPermissionSplit = null; // {total, by:{claude, codex}} — the badge's count and tooltip
  // Badge state. `host` is null until the panels are built (a pane
  // callback that fires earlier only records state; refreshBadges() runs once
  // the host exists).
  let host = null;
  let toolbarNode = null;
  let unseenTurns = 0;
  let evidenceRow = row;
  let evidenceBusy = false;
  const seen = seenMap(SESSION_VIEW_SEEN_KEY);
  const pane = mountPane(transcriptCard, sessionId, {
    // Local file links in the agent's replies open in the file viewer.
    fileLinks: createFileLinkResolver({ row, api }),
    // The view returns a real teardown (app.js route()/tabs.js), so the
    // pane must not stop itself when the LIVE tab navigates — that would
    // kill a session view kept in a pinned tab.
    stopOnHashChange: false,
    onTurnCount: (n, meta) => {
      // Under tail-first loading the count is turns
      // LOADED until history is fully backfilled: "N+" says so.
      setTurns(`${n}${meta?.hasMore ? '+' : ''} turn${n === 1 ? '' : 's'}`);
      // Only a LIVE turn boundary flips the session back to awaiting input
      // (a replayed/backfilled marker says nothing about now).
      if (meta?.live !== false) {
        needsInput = true;
        composerApi?.syncPickerLock();
        // A live turn boundary: a turn finished unseen if the transcript is
        // not open, and the report may have filed something new meanwhile.
        if (host && layout.get('transcript') !== 'expanded') { unseenTurns += 1; refreshBadges(); }
        refreshEvidence();
        git.refreshIfOpen(); // A live turn boundary re-reads git, only while the panel is open
      }
    },
    // The session ended while this view is open -- Resume replaces the composer.
    onSessionClosed: () => { closedSeen = true; swapToResume(); },
    onUsage: (usage) => { lastUsage = usage; composerApi?.setContextUsage(usage); },
    onAgentUpdate: (agents) => renderRoster(agentRosterSlot, agents),
    // Every family of request that waits for a human (Claude's
    // permission rows and, for an admin on a live Codex session, Codex's
    // approvals) is polled by the pane's one permission tick and drawn in its one
    // approve/deny block; this is the one count of them. A Claude session, an
    // exited one or a non-admin gets the Claude family only: no codex-requests call.
    permissionFamilies: permissionFamiliesFor({
      harness: row.harness, status: row.status, isAdmin: Boolean(ctx.state?.me?.isAdmin), api,
    }),
    onPermissionPending: (pending, split) => {
      lastPermissionPending = pending;
      lastPermissionSplit = split ?? null;
      composerApi?.setPermissionPending(pending);
      refreshBadges();
    },
  });

  // --- panel bodies ----------------------------------------------------------------
  const buildListSlot = el('div', { class: 'session-build-list' });
  const buildTailSlot = el('div', { class: 'session-build-tail' });
  const tailState = { stream: null, jobId: null };
  const toolState = { limit: TOOL_CALL_TIMELINE_DEFAULT_LIMIT, rows: null, body: null };
  let lastJobs = [];
  let evidenceNodes = reportEvidenceBody(row);
  let evidenceBody = null;
  // The Wake log panel (GET .../wake-log; best-effort, null until the first answer).
  const wakeState = { events: null, body: null, busy: false, registered: false };
  const wakePanelWanted = () => isSleeping(row) || (wakeState.events?.length ?? 0) > 0;
  // The summaries and badges last pushed, so a rebuilt host (below) gets them
  // back and an unchanged badge is never repainted (a repaint would restart
  // its pulse animation every poll).
  const summaries = new Map();
  const paintedBadges = new Map();
  // The child agents (collapsed lineage heads under this session), the
  // strip row under the composer and the children panel's tree. Nothing of it
  // exists until the first poll finds a descendant.
  const reportSeen = seenMap(CHILD_REPORT_SEEN_KEY);
  const childState = { rows: [], strip: null, rowNode: null, treeBody: null, tree: null, ticks: 0, timer: null, busy: false, probed: false };
  // This view IS the user looking at this session's report: a child opened from
  // its parent's strip (or from a pinned tab) stamps its own report seen.
  function stampOwnReport(seq) {
    const n = Number(seq);
    if (Number.isFinite(n) && n > 0) reportSeen.markSeen(sessionId, n);
  }
  stampOwnReport(row.reportSeq);

  function renderToolTable() {
    if (!toolState.body) return;
    if (!toolState.rows) {
      replace(toolState.body, el('p', { class: 'muted' }, 'Loading…'));
      return;
    }
    replace(toolState.body, ...toolCallTable(toolState.rows, toolState.limit, () => {
      toolState.limit = Math.min(toolState.limit + TOOL_CALL_TIMELINE_DEFAULT_LIMIT, TOOL_CALL_TIMELINE_MAX_LIMIT);
      pollToolCalls();
    }));
  }

  // The Wake log panel body -- the Wake button (a sleeping session only) above the log table.
  function renderWakeLog() {
    if (!wakeState.body) return;
    if (!wakeState.events) {
      replace(wakeState.body, el('p', { class: 'muted' }, 'Loading…'));
      return;
    }
    replace(wakeState.body,
      isSleeping(row) ? el('div', { class: 'session-wake-bar' }, el('span', { class: 'muted' }, sleepSummary(row)), wakeButton(row, api, { onWoken: pollWakeLog })) : null,
      wakeLogTable(wakeState.events));
  }

  async function pollWakeLog() {
    if (stopped || wakeState.busy) return;
    wakeState.busy = true;
    try {
      const resp = await fetchWakeLog(api, sessionId);
      if (stopped || !resp) return;
      wakeState.events = resp.events;
      setSummary('wake', wakeLogSummary(resp.events));
      if (wakePanelWanted() && !wakeState.registered) rebuildHost(); // registers the panel (and its toolbar button) once
      else renderWakeLog();
    } finally {
      wakeState.busy = false;
    }
  }

  // Mounts (and so fetches) only while the panel is expanded; the summary
  // is the last answer's "N changed", kept through a rebuilt host by summaries.
  const git = gitPanel({ sessionId, api, onSummary: (text) => setSummary('git', text) });

  // Every panel but the transcript holds its
  // content in ONE main child card — a .surf leaf (V2-BASE R1/R6 paint it: surface, hairline, the corner shadow), which
  // is also the panel's one scroller (style.css's session-canvas block). The transcript is not a card: it is the canvas.
  function panelCard(body) {
    const card = el('div', { class: 'surf session-panel-card' });
    body.append(card);
    return card;
  }

  function createHost() {
    const defs = [
      {
        id: 'transcript', title: 'Transcript', icon: 'history', keepMounted: true,
        mount(body) {
          body.append(transcriptCard);
          pane.notifyVisible?.();
          return { onShown: () => pane.notifyVisible?.() };
        },
      },
      {
        id: 'build', title: 'Build & logs', icon: 'terminal', keepMounted: true,
        mount(body) { panelCard(body).append(buildListSlot, buildTailSlot); },
      },
      {
        id: 'tools', title: 'Tool calls', icon: 'code',
        mount(body) {
          toolState.body = panelCard(body);
          renderToolTable();
          return { unmount: () => { toolState.body = null; } };
        },
      },
    ];
    // The Git panel is always registered (a session without a
    // working dir says so inside it); not keepMounted, hidden by default.
    defs.push({
      id: 'git', title: 'Git', icon: 'folder',
      mount(body) { return git.mount(panelCard(body)); },
    });
    if (evidenceNodes) {
      defs.push({
        id: 'evidence', title: 'Report evidence', icon: 'check',
        // Not keepMounted: every expand renders the CURRENT filed/evidence.
        mount(body) {
          evidenceBody = panelCard(body);
          replace(evidenceBody, ...(evidenceNodes ?? []));
          return { unmount: () => { evidenceBody = null; } };
        },
      });
    }
    // Registered for a sleeping session, or once its log holds an event (a woken lead keeps its history);
    // any other session has neither the panel nor a toolbar button.
    if (wakePanelWanted()) {
      wakeState.registered = true;
      defs.push({
        id: 'wake', title: 'Wake log', icon: 'notifications',
        // Not keepMounted: every expand renders the CURRENT log (and re-reads it).
        mount(body) {
          wakeState.body = panelCard(body);
          renderWakeLog();
          pollWakeLog();
          return { unmount: () => { wakeState.body = null; } };
        },
      });
    }
    if (childState.rows.length > 0) {
      defs.push({
        id: 'children', title: 'Child agents', icon: 'hub',
        // Not keepMounted: every expand renders the current descendants.
        mount(body) {
          childState.treeBody = panelCard(body);
          renderChildTree();
          return { unmount: () => { childState.treeBody = null; childState.tree = null; } };
        },
      });
    }
    const h = panelHost(layout, defs);
    h.element.classList.add('session-panels');
    return { h, tb: h.toolbar({ orientation: surfaceDefaults(surface).toolbar }) };
  }
  ({ h: host, tb: toolbarNode } = createHost());

  function setSummary(id, content) {
    summaries.set(id, content);
    host.setSummary(id, content);
  }

  // --- live badges ----------------------------------------------------------
  // A badge shows while its panel is NOT expanded; expanding clears it and
  // stamps what was seen (never the other way round: no badge ever changes
  // the layout).
  function applyBadge(id, badgeValue) {
    const key = JSON.stringify(badgeValue ?? null);
    if (paintedBadges.get(id) === key) return;
    paintedBadges.set(id, key);
    host.setBadge(id, badgeValue);
  }
  function refreshBadges() {
    if (stopped || !host) return;
    const open = (id) => layout.get(id) === 'expanded';
    const stamps = seen.load();
    // Build & logs
    const buildKey = `${sessionId}:build`;
    if (open('build')) {
      const latest = latestFailedStamp(lastJobs);
      if (latest && (!stamps[buildKey] || Date.parse(latest) > Date.parse(stamps[buildKey]))) seen.markSeen(buildKey, latest);
      applyBadge('build', null);
    } else {
      applyBadge('build', buildBadge(lastJobs, stamps[buildKey]));
    }
    // Transcript
    if (open('transcript')) {
      unseenTurns = 0;
      applyBadge('transcript', null);
    } else {
      applyBadge('transcript', transcriptBadge({ permissionPending: lastPermissionPending, permissionSplit: lastPermissionSplit, unseenTurns }));
    }
    // Report evidence (a no-op while the panel is not registered)
    const evidenceKey = `${sessionId}:evidence`;
    const evidenceSeq = reportSeq(evidenceRow);
    if (open('evidence')) {
      if (evidenceSeq != null && stamps[evidenceKey] !== evidenceSeq) seen.markSeen(evidenceKey, evidenceSeq);
      applyBadge('evidence', null);
    } else {
      applyBadge('evidence', evidenceBadge(evidenceRow, stamps[evidenceKey]));
    }
    // Child agents (a no-op while the panel is not registered): amber count of
    // the ones that need you + unseen reports, shown while the panel is not open.
    applyBadge('children', childState.rows.length === 0 || open('children') ? null : childrenBadge(childState.rows, reportSeen.load()));
  }

  // The tail follows the panel: it starts/stops whenever the panel opens or
  // closes (and on every job-list poll).
  function syncTail() {
    syncBuildJobTail(lastJobs, tailState, buildTailSlot, streamLog, layout.get('build'));
  }
  const unsubscribeActivity = layout.subscribe(() => { if (stopped) return; syncTail(); refreshBadges(); });

  // GET /api/agent-sessions/:id again on a live turn boundary: the report may
  // have filed/attached evidence since this view mounted. A changed report
  // re-renders the evidence panel; the very first evidence on a session that
  // mounted without any needs the panel registered, which the (static) panel
  // kit only takes at construction — so the host is rebuilt once.
  async function refreshEvidence() {
    if (stopped || !host || evidenceBusy) return;
    evidenceBusy = true;
    try {
      let fresh;
      try {
        fresh = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
      } catch {
        return; // best-effort, like the polls
      }
      if (stopped || !fresh) return;
      stampOwnReport(fresh.reportSeq);
      const next = { filed: fresh.filed, evidence: fresh.evidence, reportSeq: fresh.reportSeq };
      if (reportSeq(next) === reportSeq(evidenceRow)) return;
      evidenceRow = next;
      const nodes = reportEvidenceBody(next);
      if (!nodes) { refreshBadges(); return; }
      const hadPanel = Boolean(evidenceNodes);
      evidenceNodes = nodes;
      if (hadPanel) {
        if (evidenceBody) replace(evidenceBody, ...nodes);
        refreshBadges();
      } else {
        rebuildHost();
      }
    } finally {
      evidenceBusy = false;
    }
  }

  // Swap the panel host (and its toolbar) in place. The old host is destroyed
  // FIRST: its unmount hooks null shared references (toolState.body) that the
  // new host's mounts set again.
  function rebuildHost() {
    const hostParent = host.element.parentNode;
    const hostNext = host.element.nextSibling;
    const tbParent = toolbarNode.parentNode;
    const tbNext = toolbarNode.nextSibling;
    host.destroy();
    toolbarNode.remove();
    ({ h: host, tb: toolbarNode } = createHost());
    hostParent?.insertBefore(host.element, hostNext);
    tbParent?.insertBefore(toolbarNode, tbNext);
    paintedBadges.clear();
    for (const [id, content] of summaries) host.setSummary(id, content);
    syncTail();
    refreshBadges();
  }

  // --- dock ----------------------------------------------------------------------
  const dockMain = el('div', { class: 'session-dock-main' }, composerSlot);
  const dock = el('div', { class: 'session-dock' }, toolbarNode, dockMain);
  // A sleeping session says so right above the composer/resume slot, with the Wake button.
  if (isSleeping(row)) {
    dockMain.insertBefore(el('div', { class: 'session-sleep-row', 'data-sleeping': 'true' },
      badge(stateTone('sleeping'), stateWord('sleeping')), el('span', { class: 'muted' }, sleepSummary(row)),
      wakeButton(row, api, { onWoken: pollWakeLog })), composerSlot);
  }

  // Set on the view node itself — a fresh node per route, never leaks.
  // The view node is also the card-system
  // root (CARDS_V2_CLASSES = 'cards-v2 cards-v3', the contract for a view
  // not on panelPage) — on the page that node sits inside main.shell-main, in
  // the pop-out it is .standalone-page; never html, body or a .shell-* node.
  container.classList.add('session-layout', 'session-view', ...CARDS_V2_CLASSES.split(' '));
  container.dataset.surface = surface; // style.css hangs the pop-out's lean rules off this
  replace(container, header, host.element, agentRosterSlot, dock);
  paintHeader();
  const unsubscribeHeader = layout.subscribe(paintHeader);
  let pendingKey = JSON.stringify(row.pendingApproval ?? null);
  const unsubscribeRows = subscribeRows((rows) => {
    if (stopped) return;
    const mine = rows.find((r) => r.sessionId === sessionId);
    if (!mine) return;
    const key = JSON.stringify(mine.pendingApproval ?? null);
    if (key === pendingKey) return;
    pendingKey = key;
    paintApproval(mine);
  });
  refreshBadges(); // initial state: an unseen report, a stored 'hidden' transcript, ...

  // --- polls -----------------------------------------------------------------------
  async function pollToolCalls() {
    let rows;
    try {
      const resp = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/tool-calls?limit=${toolState.limit}`);
      rows = resp?.toolCalls ?? [];
    } catch {
      return; // best-effort: no update this pass, not a broken page
    }
    if (stopped) return;
    toolState.rows = rows;
    // The same rows annotate the transcript's tool-call
    // blocks. The pane exists before the first poll, so no buffering.
    pane.updateToolCallAnnotations(rows);
    setSummary('tools', toolCallSummary(rows, toolState.limit));
    renderToolTable();
  }

  async function pollBuildJobs() {
    let jobs;
    try {
      const resp = await api.get(`/api/build-jobs?session=${encodeURIComponent(sessionId)}&limit=${BUILD_JOB_LIST_LIMIT}`);
      jobs = resp?.jobs ?? [];
    } catch {
      return; // an older server without the route, or a transient failure
    }
    if (stopped) return;
    lastJobs = jobs;
    replace(buildListSlot, buildJobsTable(api, jobs, pollBuildJobs));
    syncTail();
    setSummary('build', buildJobsSummary(jobs));
    refreshBadges();
  }

  // --- child agents -----------------------------------------------------------
  const openChild = (r) => {
    const hash = `#/orchestrator/${encodeURIComponent(r.sessionId)}`;
    if (ctx.navigate) ctx.navigate(hash);
    else navigateHash(hash);
  };
  const expandChildren = () => layout.set('children', 'expanded');
  const docHidden = () => typeof document !== 'undefined' && document.hidden === true;

  function renderChildTree() {
    if (!childState.treeBody) return;
    if (childState.tree) { childState.tree.update(childState.rows); return; }
    childState.tree = childTree({ rows: childState.rows, onOpen: openChild, seen: reportSeen });
    replace(childState.treeBody, childState.tree);
  }

  function childSummary() {
    return childState.rows.length ? countsText(countChildren(childState.rows)) : '';
  }

  // The strip row is created on the first descendants and dropped if they all
  // go away; the panel (registered at that first moment) stays until the page
  // is reopened.
  function applyChildren(rows) {
    const had = childState.rows.length > 0;
    childState.rows = rows;
    if (rows.length === 0) {
      if (!had) return; // a leaf: no row, no panel, nothing painted
      childState.strip?.destroy();
      childState.rowNode?.remove();
      childState.strip = null;
      childState.rowNode = null;
      setSummary('children', '');
      renderChildTree();
      refreshBadges();
      return;
    }
    if (!childState.strip) {
      childState.strip = childStrip({ rows, onOpen: openChild, onExpand: expandChildren, seen: reportSeen });
      childState.rowNode = el('div', { class: 'session-children-row' }, childState.strip.node);
      dockMain.append(childState.rowNode);
    } else {
      childState.strip.update(rows);
    }
    setSummary('children', childSummary());
    if (!had) {
      rebuildHost(); // registers the panel (and its toolbar button) once
      startChildTimer();
    } else {
      renderChildTree();
      refreshBadges();
    }
  }

  async function pollChildren() {
    if (stopped || childState.busy || docHidden()) return;
    // The pop-out is lean: one probe at mount, and no more requests unless it found descendants.
    if (surface === 'popout' && childState.probed && childState.rows.length === 0) return;
    childState.busy = true;
    try {
      let resp;
      try {
        resp = await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(workspace ?? 'all')}&under=${encodeURIComponent(sessionId)}&wholeLineage=1&includeQuick=1&limit=${CHILDREN_LIMIT}`);
      } catch {
        return; // best-effort, like the other polls
      }
      if (stopped) return;
      childState.probed = true;
      const list = Array.isArray(resp) ? resp : (resp?.sessions ?? []);
      applyChildren(collapseLineages(list.filter((r) => r && r.sessionId !== sessionId)));
    } finally {
      childState.busy = false;
    }
  }

  function childTick() {
    if (stopped || docHidden()) return;
    childState.ticks += 1;
    if (childState.rows.length === 0 && childState.ticks % LEAF_PROBE_TICKS !== 0) return;
    pollChildren();
  }
  function startChildTimer() {
    if (!childState.timer && !stopped) childState.timer = setInterval(childTick, POLL_MS);
  }
  // Coming back to the tab refreshes at once (sessionStore.js does the same).
  const onVisibilityChange = () => { if (!docHidden()) pollChildren(); };
  document.addEventListener?.('visibilitychange', onVisibilityChange);

  // Orphan guard. The pane no longer stops itself on a hashchange, so this
  // view must not outlive its node when nobody calls teardown: app.js's
  // route() drops the teardown of a render that a newer navigation
  // superseded (`if (seq !== renderSeq) return;`), and a pinned tab's
  // ctx.refresh() result is not recorded by tabs.js. Every live or pinned
  // tab node stays in the document (inactive ones only get `hidden`), so a
  // node out of the document for ORPHAN_TICKS ticks is gone for good.
  let detachedTicks = 0;
  function orphanCheck() {
    if (container.isConnected) { detachedTicks = 0; return false; }
    detachedTicks += 1;
    if (detachedTicks < ORPHAN_TICKS) return false;
    teardown();
    return true;
  }

  pollToolCalls();
  const toolCallTimer = setInterval(() => { if (!orphanCheck()) pollToolCalls(); }, POLL_MS);
  pollWakeLog();
  pollBuildJobs();
  const buildJobsListTimer = setInterval(pollBuildJobs, POLL_MS);
  pollChildren();
  if (surface !== 'popout') startChildTimer();

  // Resuming re-opens the whole view from scratch through ctx.refresh(); this view's own streams/timers are stopped
  // first, since a pinned tab's refresh result is not recorded as its teardown.
  const onResumed = () => { teardown(); ctx.refresh(); };

  // The composer is chosen at mount, but a session can end while the view is open (the stream's
  // session-closed frame) and a send to it answers 409 not_live. Re-read the row; when it can be resumed, the Resume
  // panel takes the composer's place and the typed text is carried to the composer the resumed view mounts.
  // `fromSend` skips the in-flight guard: the send that just failed is the one that called us.
  async function swapToResume({ fromSend = false } = {}) {
    if (stopped || swapping || !composerApi) return;
    if (!fromSend && composerApi.isSending?.()) return; // a restart-with-settings send is killing/respawning the process
    swapping = true;
    try {
      let fresh;
      try {
        fresh = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
      } catch {
        return; // best-effort: the composer stays, and its own send error says what happened
      }
      if (stopped || !composerApi || !fresh || !canResumeFn(fresh)) return;
      if (!fromSend && composerApi.isSending?.()) return;
      const draft = composerApi.getDraft?.() ?? '';
      composerApi.detachMentions?.();
      composerApi = null;
      if (draft.trim()) carriedDrafts.set(sessionId, draft);
      replace(composerSlot);
      mountResume(composerSlot, { sessionId, row: fresh, draft: draft.trim(), onResumed });
    } finally {
      swapping = false;
    }
  }

  // --- composer or resume panel -------------------------------------------------------
  const ready = (async () => {
    if (canResumeFn(row)) {
      // A composer with nothing live behind it can only 404/hang — the
      // resume panel replaces it (the toolbar stays: it lives in the dock).
      mountResume(composerSlot, { sessionId, row, onResumed });
      return;
    }
    // Endpoints are instance-level; the harness list says whether this row's harness takes images.
    const [providers, harnesses] = await Promise.all([
      api.get('/api/endpoints').catch(() => []),
      api.get('/api/harnesses').catch(() => []),
    ]);
    if (stopped) return;
    composerApi = mountComposerFn(composerSlot, {
      sessionId, providers, getNeedsInput: () => needsInput, workspace,
      sessionSettings: { harness: row.harness, model: row.model, permissionMode: row.permissionMode, effort: row.effort },
      // Restart-with-settings needs Claude's own session id
      // to --resume, and POST .../resume is admin-only.
      canRestart: Boolean(row.externalSessionId) && Boolean(ctx.state?.me?.isAdmin),
      // Esc-interrupt hits the admin-only POST .../stop.
      canStop: Boolean(ctx.state?.me?.isAdmin),
      onSent: () => { needsInput = false; },
      imagesSupported: harnessSupportsImages(harnesses, row.harness),
      onNotLive: () => swapToResume({ fromSend: true }),
      initialText: carriedDrafts.get(sessionId) ?? '',
    });
    carriedDrafts.delete(sessionId);
    if (lastUsage) composerApi.setContextUsage(lastUsage);
    if (lastPermissionPending) composerApi.setPermissionPending(lastPermissionPending);
    if (closedSeen) swapToResume(); // the stream ended before the composer existed
  })();

  // The pane's SSE loop and the timers outlive this node if it is detached
  // without a teardown — app.js forwards this to route()/tabs.js. The DOM
  // is left in place on purpose: on resume the old view stays on screen
  // until ctx.refresh() swaps the new one in.
  function teardown() {
    if (stopped) return;
    stopped = true;
    pane.stop();
    clearInterval(toolCallTimer);
    clearInterval(buildJobsListTimer);
    if (childState.timer) clearInterval(childState.timer);
    childState.timer = null;
    childState.strip?.destroy();
    document.removeEventListener?.('visibilitychange', onVisibilityChange);
    if (tailState.stream) {
      tailState.stream.stop();
      tailState.stream = null;
    }
    unsubscribeHeader();
    unsubscribeRows?.();
    unsubscribeActivity();
    git.destroy();
  }
  teardown.ready = ready;
  return teardown;
}
