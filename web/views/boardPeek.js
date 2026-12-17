// SPDX-License-Identifier: AGPL-3.0-or-later
// The Peek card's body — what ONE picked session is doing, without leaving the board. No mount of its own, no
// panels.js / panelLayout.js / orchestratorBoard.js import: the build-job line is INJECTED (the board passes boardGate's
// jobLine), and so are the way to look up a row, the tree's order and the way to pick. The CSS lives in style.css.
//
// THE CARD STANDS IN ANY HOST. `peekPanel(...)` returns { element, ... } and the element carries no assumption about where it
// is mounted: `mountPeek(host, opts)` appends it to any element and returns the same panel (it is mounted over the graph's
// canvas the same way; moving `panel.element` between hosts keeps the pick, the tab and the fetched data; `getTab()` / `setTab()`
// / `onTab` carry the tab across a second instance).
//
// peekPanel({ getRow, api?, renderJob, jobsFor?, canControl?, getSeen?, getThreads?, confirm?, navigate?, openWindow?,
//             onMessage?, getOrder?, onPick?, tab?, onTab?, intervalMs? })
//             -> { element, setPicked(id), refresh(), getTab(), setTab(tab), setCanvas(on), isFolded(), destroy() }
//   getRow(id)      — the store's row for a session (sync; undefined when not on the page).
//   getOrder()      — the sessionIds of the tree in the order it draws them (boardTree's `ids`). With onPick it makes the
//                     counter "‹ 2 / 25 ›": the arrows STEP THE TREE'S PICK (they call onPick(prevId | nextId); the pick lives
//                     in the board, ?pick=). Without either, no counter is drawn (no dead control).
//   api             — { get, post } (api.js's `api` by default).
//   renderJob(job)  — a node for one build job; jobsFor(sessionId) -> the session's jobs.
//   canControl      — true for an admin: Interrupt and Stop exist only then (the
//                     session-control routes are admin-gated, as on the session page).
//   getSeen()       — the board's sessionId -> updatedAt map (the unread dot).
//   getThreads()    — the attention feed's inbox threads (already fetched by the board; Message
//                     reads them, this panel never fetches them).
//   confirm         — dialog.js's confirm() by default; Stop asks through it first.
//   setPicked(id|null) — pick (or clear) the session. A new pick resets the panel and
//                     fetches outline AND changes once.
//   setCanvas(on)   — the card stands over the expanded graph's canvas (on) or in the Peek panel under the graph (off). On the
//                     canvas it carries a chevron in front of the title that folds it to its title line (the head's first line);
//                     the fold is kept while the card is moved and is not drawn in the panel. The pick, the tab and the fetched
//                     data are the card's own and do not change with the host.
//   refresh()       — repaint the head, counter, facts, tabs, jobs and buttons from the store's CURRENT row and the
//                     tree's CURRENT order. The board calls it on every store patch. It never fetches.
//
// The card: line 1 of the head (title, state / role / iteration chips, the counter, Open session), line 2 (the rest of
// the title after its first ": ", then the row's other badges), the four facts (Work item, Where, Activity, Now), four
// tabs — Last turns, Changes, Report, Build jobs — and the buttons (Open in window, Message, Interrupt, Stop).
// Allow / Deny are NOT built (the board does not offer them either).
//
// Fetch rule (the changes route runs git on the server): outline on pick and every
// intervalMs (5 s) while a session is picked, the document is visible and the panel is
// not destroyed; changes on pick and on the Refresh button ONLY; the session route (GET /api/agent-sessions/:id: the
// `filed` task ids and the `evidence` paths of the latest report) only when the Report tab is opened on a session that
// has reported, once per report. The live routes serve no report TEXT, so the Report tab draws what they do serve:
// "Report #N filed", the filed work and the evidence paths, and a link to the session page for the report itself.
// A response for a session that is no longer picked (or that a newer request of the same kind superseded) is dropped.
//
// Buttons: Open session (#/orchestrator/:id), Open in window (the standalone route, same
// URL/window name/size rule as orchestratorSession.js's "Open in Kaarne window"), Message
// (boardMessage.js's messageAgent, shared with the Lanes lead line: a thread from the agent in
// getThreads() -> #/inbox/:id; none -> a quick-message card that posts to the agent and stays
// here; the transcript is the separate Open session button),
// Interrupt (POST …/interrupt, as the composer's Esc) and Stop (POST …/stop, as the board's
// delete cascade; it ENDS a running agent, so it asks first). Message / Interrupt / Stop
// are for a running session; Interrupt and Stop also need canControl.
//
// CSP: no style strings. Class names (rules in style.css): board-peek, board-peek-empty,
// board-peek-body, board-peek-head, board-peek-head1, board-peek-head2, board-peek-title, board-peek-chips,
// board-peek-counter, board-peek-step, board-peek-sub, board-peek-flags, board-peek-facts, board-peek-fact,
// board-peek-gone, board-peek-now, board-peek-tabs, board-peek-tab, board-peek-tab-n, board-peek-pane, board-peek-turns,
// board-peek-turn, board-peek-jobs, board-peek-changes-head, board-peek-files, board-peek-file, board-peek-file-status,
// board-peek-file-path, board-peek-file-count, board-peek-summary, board-peek-report, board-peek-report-list,
// board-peek-none, board-peek-actions, board-peek-result.

import { api as defaultApi, friendlyMessage } from '../api.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { el, replace, notice, fmtAgo, fmtDuration } from '../dom.js';
import { confirm as defaultConfirm } from '../ui/dialog.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { chip } from '../ui/chips.js';
import { sessionStateKey, stateWord, stateTone } from '../ui/sessionStateWords.js';
import { sessionBadgeGroups } from './sessionBadges.js';
import { messageAgent } from './boardMessage.js';
import { parsePorcelain, statusInfo } from './sessionGit.js';
import { readKey } from '../ui/prefs.js';

const TURNS_SHOWN = 5;
const TABS = [['turns', 'Last turns'], ['changes', 'Changes'], ['report', 'Report'], ['jobs', 'Build jobs']];
const TAB_KEYS = TABS.map(([k]) => k);
const FILES_SHOWN = 50;
const STANDALONE_RECT_KEY = 'kaarne.orchestrator.standalone.rect'; // orchestratorSession.js's key
const STANDALONE_DEFAULT_SIZE = { width: 520, height: 900 };

const enc = encodeURIComponent;
const sessionPath = (id) => `/api/agent-sessions/${enc(id)}`;
const sessionHref = (id) => `#/orchestrator/${enc(id)}`;
// fmtDuration floors to whole minutes ("0m" for 40 s): a tool call is often shorter.
const fmtFor = (sec) => (sec < 60 ? `${Math.max(0, Math.floor(sec))}s` : fmtDuration(sec));
const clamp = (v, min, max) => Math.min(Math.max(v, min), max);

// --- pure ---------------------------------------------------------------------

// The lane of a row: the direct child of the root lead that the row sits under
// (a Chief's Overseer for a worker). A root, or a direct child of the root, has none
// here — those share the "direct" column. Walks getRow upward, bounded and cycle-safe.
export function laneOf(row, getRow) {
  const chain = [row];
  const seen = new Set([row.sessionId]);
  let cursor = row;
  for (let i = 0; i < 8; i += 1) {
    const parentId = cursor.parentSessionId ?? cursor.spawnedBySessionId ?? null;
    const parent = parentId && !seen.has(parentId) ? getRow(parentId) : null;
    if (!parent) break;
    seen.add(parent.sessionId);
    chain.push(parent);
    cursor = parent;
  }
  if (chain.length < 3) return null;
  const head = chain[chain.length - 2];
  return head.title || head.sessionId;
}

// `git diff --stat` text -> { perFile: Map(path -> changed lines), summary: last line }.
export function parseDiffStat(text) {
  const perFile = new Map();
  let summary = '';
  for (const line of String(text ?? '').split('\n')) {
    const m = /^\s*(.+?)\s+\|\s+(\d+)\b/.exec(line);
    if (m) perFile.set(m[1], Number(m[2]));
    else if (/\bfiles? changed\b/.test(line)) summary = line.trim();
  }
  return { perFile, summary };
}

// "Overseer — plan X (resume): what it does" -> { short: "Overseer — plan X (resume)", rest: "what it does" } (the first ": ").
export function splitTitle(title) {
  const text = String(title ?? '');
  const at = text.indexOf(': ');
  return at < 0 ? { short: text, rest: '' } : { short: text.slice(0, at), rest: text.slice(at + 2) };
}

// The "Now" fact: what the session is doing, in one line, for every state a row can be in.
export function nowWords(row) {
  if (!row) return '';
  const call = row.lastToolCall ?? null;
  if (row.status === 'sleeping' || (row.status === 'running' && row.sleptAt)) return `asleep · ${fmtAgo(row.sleptAt ?? row.updatedAt)}`;
  if (row.status !== 'running') return `${row.status === 'killed' ? 'stopped' : 'ended'} · ${fmtAgo(row.updatedAt)}${row.reportSeq > 0 ? ` · after report #${row.reportSeq}` : ''}`;
  if (row.waiting && call && !call.endedAt) return `waiting · ${fmtAgo(row.waiting.since ?? call.startedAt)}`;
  if (!call) return 'no tool call yet';
  if (!call.endedAt) return `in ${call.name} for ${row.inToolForSec != null ? fmtFor(row.inToolForSec) : fmtAgo(call.startedAt)}`;
  return `last call ${call.name} · ${fmtAgo(call.endedAt)}`;
}

// --- default browser hooks ----------------------------------------------------

function defaultOpenWindow(sessionId) {
  let rect = {};
  try { rect = JSON.parse(readKey(STANDALONE_RECT_KEY) || '{}'); } catch { /* corrupt -- defaults */ }
  const width = Number.isFinite(rect.width) ? clamp(rect.width, 200, 8000) : STANDALONE_DEFAULT_SIZE.width;
  const height = Number.isFinite(rect.height) ? clamp(rect.height, 200, 8000) : STANDALONE_DEFAULT_SIZE.height;
  const parts = [`width=${width}`, `height=${height}`, 'menubar=no', 'toolbar=no', 'location=no', 'status=no', 'resizable=yes'];
  // Same clamps as orchestratorSession.js (a wild stored coordinate once crashed window creation).
  if (Number.isFinite(rect.left)) parts.push(`left=${clamp(rect.left, -20000, 20000)}`);
  if (Number.isFinite(rect.top)) parts.push(`top=${clamp(rect.top, -20000, 20000)}`);
  window.open(`${location.origin}${location.pathname}${sessionHref(sessionId)}/standalone`, `kaarne-orchestrator-${sessionId}`, parts.join(','));
}

function defaultNavigate(hash) { navigateHash(hash); }

// -- the panel -----------------------------------------------------------------

export function peekPanel({
  getRow, api = defaultApi, renderJob = () => null, jobsFor = () => [], canControl = false,
  getSeen = () => ({}), getThreads = () => [], confirm = defaultConfirm, navigate = defaultNavigate, openWindow = defaultOpenWindow,
  onMessage = null, getOrder = null, onPick = null, tab: initialTab = 'turns', onTab = null, intervalMs = 5000,
} = {}) {
  let picked = null;
  let destroyed = false;
  let timer = null;
  let outlineSeq = 0;
  let changesSeq = 0;
  let reportSeq = 0;
  let tab = TAB_KEYS.includes(initialTab) ? initialTab : 'turns';
  let outline = { status: 'loading' }; // loading | ok {turns} | error {message}
  let changes = { status: 'loading' }; // loading | ok {data} | error {message}
  let report = { status: 'idle', seq: null }; // idle | loading | ok {filed, evidence} | error {message}; seq = the report number it was read for
  let actionsSig = null;

  const emptyLine = el('p', { class: 'board-peek-empty muted' }, 'Pick a session in the tree');

  // The head: line 1 (title, chips, counter, Open session), line 2 (the rest of the title, the other badges).
  const titleEl = el('strong', { class: 'board-peek-title' });
  const chipsEl = el('span', { class: 'board-peek-chips' });
  const stepTitle = 'Steps through the rows of the tree; ↑ and ↓ do the same';
  const stepBack = el('button', { class: 'btn btn-small board-peek-step', type: 'button', 'aria-label': 'Previous row', title: stepTitle, onclick: () => step(-1) }, '‹');
  const stepNext = el('button', { class: 'btn btn-small board-peek-step', type: 'button', 'aria-label': 'Next row', title: stepTitle, onclick: () => step(1) }, '›');
  const countEl = el('span', { class: 'board-peek-count' });
  const counterEl = el('span', { class: 'board-peek-counter' }, stepBack, countEl, stepNext);
  const openBtn = el('button', { class: 'btn btn-small btn-primary', type: 'button', title: 'Open the session page — its transcript', onclick: () => { if (picked) navigate(sessionHref(picked)); } }, 'Open session');
  const subEl = el('span', { class: 'board-peek-sub' });
  const flagsEl = el('span', { class: 'board-peek-flags' });
  // The chevron of the card on the expanded graph's canvas — drawn only there (setCanvas), folds the card to its title line
  let folded = false;
  const chevron = el('button', { class: 'board-peek-chevron', type: 'button', hidden: true, 'aria-expanded': 'true', onclick: () => setFolded(!folded) }, '▾');
  chevron.hidden = true;
  const head = el('div', { class: 'board-peek-head' },
    el('div', { class: 'board-peek-head1' }, chevron, titleEl, chipsEl, el('span', { class: 'board-peek-acts' }, counterEl, openBtn)),
    el('div', { class: 'board-peek-head2' }, subEl, flagsEl));

  const facts = el('dl', { class: 'board-peek-facts' });
  const tabButtons = new Map(TABS.map(([key, label]) => [key, {
    count: el('span', { class: 'board-peek-tab-n' }),
    node: el('button', { class: 'board-peek-tab', type: 'button', 'aria-pressed': 'false', onclick: () => setTab(key) }, label),
  }]));
  for (const t of tabButtons.values()) t.node.append(t.count);
  const tabs = el('div', { class: 'board-peek-tabs', role: 'group', 'aria-label': 'Peek tabs' }, ...[...tabButtons.values()].map((t) => t.node));
  const pane = el('div', { class: 'board-peek-pane' });
  const result = el('div', { class: 'board-peek-result' });
  const actions = el('div', { class: 'board-peek-actions' });
  const refreshBtn = el('button', { class: 'btn btn-small', type: 'button', onclick: () => loadChanges() }, 'Refresh');
  const body = el('div', { class: 'board-peek-body' }, head, facts, tabs, pane, result, actions);
  // .surf = the Peek panel's one leaf card under the card system (style.css V2-BASE).
  const element = el('div', { class: 'board-peek surf' }, emptyLine, body);

  function setFolded(next) {
    folded = Boolean(next);
    if (folded) element.dataset.folded = '1'; else delete element.dataset.folded;
    chevron.setAttribute('aria-expanded', folded ? 'false' : 'true');
    const words = folded ? 'Open the Peek card' : 'Fold the Peek card to its title line';
    chevron.title = words;
    chevron.setAttribute('aria-label', words);
  }
  setFolded(false);

  const currentRow = () => (picked ? getRow(picked) ?? null : null);
  const orderIds = () => { try { return getOrder ? [...(getOrder() ?? [])] : []; } catch { return []; } };
  const jobsOf = () => (picked ? jobsFor(picked) ?? [] : []);

  // --- the counter ---------------------------------------------------------------

  function paintCounter() {
    const ids = orderIds();
    const at = picked ? ids.indexOf(picked) : -1;
    counterEl.hidden = !(onPick && at !== -1);
    if (counterEl.hidden) return;
    replace(countEl, el('b', {}, String(at + 1)), ` / ${ids.length}`);
    stepBack.disabled = at <= 0;
    stepNext.disabled = at >= ids.length - 1;
  }

  function step(delta) {
    const ids = orderIds();
    const at = picked ? ids.indexOf(picked) : -1;
    const next = ids[at + delta];
    if (at === -1 || next == null || !onPick) return;
    onPick(next);
  }

  // --- paint -------------------------------------------------------------------

  function paintHead(row) {
    const { short, rest } = splitTitle(row?.title || picked);
    titleEl.textContent = short;
    titleEl.title = row?.title || picked;
    subEl.textContent = rest;
    subEl.hidden = !rest;
    if (!row) { replace(chipsEl); replace(flagsEl); return; }
    const key = sessionStateKey(row);
    const iteration = row.lineage?.iteration ?? row.rotationIteration ?? 1;
    // The open tool call and the wait are the "Now" fact: the badges that say the same are left out of line 2.
    const groups = sessionBadgeGroups({ ...row, lastToolCall: null, waiting: null }, getSeen() ?? {}, { stateWordShown: true });
    replace(chipsEl,
      ...groups.lead,
      chip(stateWord(key), { tone: stateTone(key) }),
      row.role ? el('span', { class: 'board-peek-role chip chip-p0' }, row.role) : null,
      iteration > 1 ? el('span', { class: 'board-peek-iteration chip chip-p0' }, `iteration ${iteration}`) : null);
    replace(flagsEl, ...[...groups.title, ...groups.status].filter(Boolean));
  }

  function fact(label, value) { return el('div', { class: 'board-peek-fact' }, el('dt', {}, label), el('dd', {}, value)); }

  function paintFacts(row) {
    if (!row) {
      replace(facts, el('p', { class: 'board-peek-gone muted' }, 'This session is not on the board right now.'));
      return;
    }
    const lane = laneOf(row, getRow);
    const where = [row.workspaceSlug, row.repo?.repoKey ?? row.repo?.label, lane].filter(Boolean).join(' · ');
    const call = row.status === 'running' && row.lastToolCall && !row.lastToolCall.endedAt && row.inToolForSec != null ? row.lastToolCall : null;
    const workItem = row.origin ? (row.origin.title || row.origin.id) : 'Ad-hoc';
    const activity = `${row.turnCount ?? 0} turns · ${row.toolCallCount ?? 0} tool calls · ${row.filesTouched ?? 0} files · updated ${fmtAgo(row.updatedAt)}`;
    const now = nowWords(row);
    replace(facts,
      fact('Work item', el('span', { class: 'board-peek-text', title: workItem }, workItem)),
      fact('Where', el('span', { class: 'board-peek-text', title: where || '—' }, where || '—')),
      fact('Activity', el('span', { class: 'board-peek-text', title: activity }, activity)),
      fact('Now', el('span', { class: call ? 'board-peek-text board-peek-now' : 'board-peek-text', title: call?.inputPreview ? `${now} ${call.inputPreview}` : now },
        now,
        call?.inputPreview ? el('span', { class: 'mono' }, ` ${call.inputPreview}`) : null)));
  }

  function noneLine(text) { return el('p', { class: 'board-peek-none muted small' }, text); }

  function turnsPane() {
    if (outline.status === 'loading') return [noneLine('Loading turns…')];
    if (outline.status === 'error') return [noneLine(`Turns unavailable — ${outline.message}`)];
    const turns = outline.turns.slice(-TURNS_SHOWN);
    if (!turns.length) return [noneLine('No turns yet.')];
    return [el('div', { class: 'board-peek-turns' }, ...turns.map((t, i) => {
      const open = (t.questions ?? []).filter((q) => q.status === 'open').length;
      return el('div', { class: 'board-peek-turn' },
        el('b', {}, `#${(t.index ?? outline.turns.length - turns.length + i) + 1}`), ' ',
        el('span', {}, t.label || '(no label)'),
        t.toolCalls ? el('span', { class: 'muted' }, ` · ${t.toolCalls} call${t.toolCalls === 1 ? '' : 's'}`) : null,
        open ? el('span', { class: 'muted' }, ` · ${open} open question${open === 1 ? '' : 's'}`) : null);
    }))];
  }

  // The changes the tab's count and its list agree on: null while loading, failed or without a working directory.
  function changeEntries() {
    if (changes.status !== 'ok' || changes.data?.status == null) return null;
    return parsePorcelain(changes.data.status);
  }

  function changesPane() {
    refreshBtn.disabled = changes.status === 'loading';
    const line = (text) => el('div', { class: 'board-peek-changes-head' }, el('span', { class: 'board-peek-summary muted small' }, text), refreshBtn);
    if (changes.status === 'loading') return [line('Loading changes…')];
    if (changes.status === 'error') return [line(`Changes unavailable — ${changes.message}`)];
    const data = changes.data ?? {};
    if (data.status == null) return [line('No working directory for this session.')];
    const entries = parsePorcelain(data.status);
    if (!entries.length) return [line('Working tree clean.')];
    const { perFile, summary } = parseDiffStat(data.diffStat);
    return [
      line(summary || `${entries.length} file${entries.length === 1 ? '' : 's'} changed`),
      el('ul', { class: 'board-peek-files' }, [
        ...entries.slice(0, FILES_SHOWN).map((e) => {
          const info = statusInfo(e.code);
          const n = perFile.get(e.path);
          return el('li', { class: 'board-peek-file' },
            el('span', { class: `board-peek-file-status git-status-${info.kind}`, title: info.label }, info.letter),
            el('span', { class: 'board-peek-file-path mono' }, e.renamedFrom ? `${e.renamedFrom} → ${e.path}` : e.path),
            n != null ? el('span', { class: 'board-peek-file-count muted' }, ` ${n}`) : null);
        }),
        entries.length > FILES_SHOWN ? el('li', { class: 'muted' }, `+${entries.length - FILES_SHOWN} more`) : null,
      ]),
    ];
  }

  function listOf(label, items) {
    const list = (items ?? []).filter((x) => x != null && x !== '').map(String);
    if (!list.length) return null;
    return el('div', { class: 'board-peek-report-list' }, el('span', { class: 'board-peek-report-label muted' }, label),
      ...list.map((x) => el('span', { class: 'board-peek-report-item mono', title: x }, x)));
  }

  function reportPane(row) {
    if (!row || !(row.reportSeq > 0)) return [noneLine('This session has not reported.')];
    const parts = [el('p', { class: 'board-peek-summary small' }, `Report #${row.reportSeq} filed — `, el('a', { href: sessionHref(row.sessionId) }, 'read it on the session page'))];
    if (report.status === 'loading') parts.push(noneLine('Loading what it filed…'));
    else if (report.status === 'error') parts.push(noneLine(`What it filed is unavailable — ${report.message}`));
    else if (report.status === 'ok') parts.push(listOf('Filed', report.filed), listOf('Evidence', report.evidence));
    return parts.filter(Boolean);
  }

  function jobsPane() {
    const jobs = jobsOf();
    if (!jobs.length) return [noneLine('This session has no build job.')];
    return [el('div', { class: 'board-peek-jobs' }, ...jobs.map((j) => renderJob(j)).filter(Boolean))];
  }

  function paintTabs(row) {
    const entries = changeEntries();
    const counts = {
      turns: outline.status === 'ok' ? Math.min(outline.turns.length, TURNS_SHOWN) : 0,
      changes: entries ? entries.length : 0,
      report: row?.reportSeq > 0 ? `#${row.reportSeq}` : 0,
      jobs: jobsOf().length,
    };
    for (const [key, t] of tabButtons) {
      t.node.setAttribute('aria-pressed', key === tab ? 'true' : 'false');
      t.count.textContent = counts[key] || '';
      t.count.hidden = !counts[key];
    }
  }

  function paintPane(row) {
    if (tab === 'report' && row?.reportSeq > 0 && report.seq !== row.reportSeq && report.status !== 'loading') loadReport(row.reportSeq);
    const nodes = tab === 'turns' ? turnsPane() : tab === 'changes' ? changesPane() : tab === 'report' ? reportPane(row) : jobsPane();
    replace(pane, ...nodes);
    pane.dataset.paneOf = tab;
  }

  // The tabs' counts and the open pane: what a fetch landing repaints.
  function paintTabbed() {
    if (!picked || destroyed) return;
    const row = currentRow();
    paintTabs(row);
    paintPane(row);
  }

  function setTab(next) {
    if (!TAB_KEYS.includes(next) || next === tab) return;
    tab = next;
    paintTabbed();
    if (onTab) onTab(tab);
  }

  function showResult(kind, text) { replace(result, notice(kind, text)); }

  async function doInterrupt(btn) {
    const id = picked;
    btn.disabled = true;
    try {
      const res = await api.post(`${sessionPath(id)}/interrupt`);
      if (id === picked && !destroyed) {
        const ready = res?.respawned || res?.mechanism === 'control_request';
        showResult('info', ready ? 'Interrupted — ready for your next message.' : 'Interrupt sent.');
        notify(ready ? 'Interrupted — ready for your next message.' : 'Interrupt sent.', { variant: 'info' }); // UX-NOTICES
      }
    } catch (e) {
      if (id === picked && !destroyed) showResult('critical', friendlyMessage(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally { btn.disabled = false; }
  }

  async function doStop(btn) {
    const id = picked;
    const row = currentRow();
    const name = row?.title || id;
    const ok = await confirm({
      title: `Stop “${name}”?`,
      body: 'This ends the running agent. Anything it has not finished is lost; a stopped session can be resumed from its page.',
      confirmLabel: 'Stop session', danger: true,
    });
    if (!ok) return;
    btn.disabled = true;
    try {
      await api.post(`${sessionPath(id)}/stop`, {});
      if (id === picked && !destroyed) showResult('info', 'Stop sent.');
      notify(`Stop sent to “${name}”.`, { variant: 'success' }); // UX-NOTICES
    } catch (e) {
      if (id === picked && !destroyed) showResult('critical', friendlyMessage(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally { btn.disabled = false; }
  }

  // The agent's open Inbox thread if the feed has one, else the quick-message card.
  function defaultMessage(id) {
    const row = currentRow();
    messageAgent(id, {
      ids: row?.lineage?.memberIds ?? [id], title: row?.title || id, getThreads, navigate, api,
    });
  }

  function paintActions(row) {
    const running = row?.status === 'running';
    const sig = `${picked}|${running}|${canControl}`;
    if (sig === actionsSig) return; // keep the buttons (and their focus) across polls
    actionsSig = sig;
    const id = picked;
    const btns = [el('button', { class: 'btn btn-small', type: 'button', onclick: () => openWindow(id) }, 'Open in window')];
    if (running) btns.push(el('button', { class: 'btn btn-small', type: 'button', onclick: () => (onMessage ?? defaultMessage)(id) }, 'Message'));
    if (running && canControl) {
      const interrupt = el('button', { class: 'btn btn-small', type: 'button', title: 'Cancels the tool call in flight', onclick: () => doInterrupt(interrupt) }, 'Interrupt');
      const stop = el('button', { class: 'btn btn-small btn-danger', type: 'button', onclick: () => doStop(stop) }, 'Stop');
      btns.push(interrupt, stop);
    }
    replace(actions, ...btns);
  }

  function paintAll() {
    const row = currentRow();
    emptyLine.hidden = Boolean(picked);
    body.hidden = !picked;
    if (!picked) return;
    paintHead(row);
    paintCounter();
    paintFacts(row);
    paintTabs(row);
    paintPane(row);
    paintActions(row);
  }

  // --- fetch -------------------------------------------------------------------

  async function loadOutline() {
    const id = picked;
    const seq = ++outlineSeq;
    try {
      const res = await api.get(`${sessionPath(id)}/outline`, { fresh: true });
      if (destroyed || id !== picked || seq !== outlineSeq) return;
      outline = Array.isArray(res?.turns) ? { status: 'ok', turns: res.turns } : { status: 'error', message: 'unexpected answer' };
    } catch (e) {
      if (destroyed || id !== picked || seq !== outlineSeq) return;
      outline = { status: 'error', message: friendlyMessage(e) };
    }
    paintTabbed();
  }

  async function loadChanges() {
    const id = picked;
    if (!id || destroyed) return;
    const seq = ++changesSeq;
    changes = { status: 'loading' };
    paintTabbed();
    try {
      const res = await api.get(`${sessionPath(id)}/changes`, { fresh: true });
      if (destroyed || id !== picked || seq !== changesSeq) return;
      changes = { status: 'ok', data: res };
    } catch (e) {
      if (destroyed || id !== picked || seq !== changesSeq) return;
      changes = { status: 'error', message: friendlyMessage(e) };
    }
    paintTabbed();
  }

  // What the latest report filed and attached (the session route's `filed` / `evidence`): once per report number.
  async function loadReport(forSeq) {
    const id = picked;
    if (!id || destroyed) return;
    const seq = ++reportSeq;
    report = { status: 'loading', seq: forSeq };
    try {
      const res = await api.get(sessionPath(id), { fresh: true });
      if (destroyed || id !== picked || seq !== reportSeq) return;
      report = { status: 'ok', seq: forSeq, filed: Array.isArray(res?.filed) ? res.filed : [], evidence: Array.isArray(res?.evidence) ? res.evidence : [] };
    } catch (e) {
      if (destroyed || id !== picked || seq !== reportSeq) return;
      report = { status: 'error', seq: forSeq, message: friendlyMessage(e) };
    }
    paintTabbed();
  }

  function stopTimer() { if (timer != null) { clearInterval(timer); timer = null; } }

  function startTimer() {
    stopTimer();
    timer = setInterval(() => {
      if (destroyed || !picked || document.hidden) return;
      loadOutline();
    }, intervalMs);
  }

  // --- API ---------------------------------------------------------------------

  paintAll();

  return {
    element,
    setPicked(sessionId) {
      if (destroyed) return;
      const next = sessionId || null;
      if (next === picked) { paintAll(); return; }
      picked = next;
      outlineSeq += 1; changesSeq += 1; reportSeq += 1; // anything in flight belongs to the previous pick
      outline = { status: 'loading' };
      changes = { status: 'loading' };
      report = { status: 'idle', seq: null };
      actionsSig = null;
      replace(result);
      paintAll();
      if (!picked) { stopTimer(); return; }
      startTimer();
      loadOutline();
      loadChanges();
    },
    refresh() { if (!destroyed) paintAll(); },
    getTab: () => tab,
    setTab,
    setCanvas(on) {
      chevron.hidden = !on;
      if (on) element.dataset.onCanvas = '1'; else delete element.dataset.onCanvas;
    },
    isFolded: () => folded,
    destroy() {
      destroyed = true;
      stopTimer();
    },
  };
}

// The card in a host of the caller's choice (the Cockpit's Peek panel; the graph's canvas): appends the card's element to
// `host` and returns the panel; destroying the panel also takes the element out of the host.
export function mountPeek(host, opts = {}) {
  const panel = peekPanel(opts);
  host.append(panel.element);
  const destroy = panel.destroy;
  panel.destroy = () => { destroy(); panel.element.remove(); };
  return panel;
}
