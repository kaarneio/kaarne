// SPDX-License-Identifier: AGPL-3.0-or-later
// The sessions list, under Knowledge.
//
// Sessions are memory rows with kind="session" (session(action="touch")'s
// own upsert target) — visible here as their own list instead
// of mixed into the general Memories tab. GET /api/memories now excludes
// kind="session" by default (this page's own addition) so the two views
// stay disjoint without either one hand-filtering the other's rows —
// same convention the MCP search tool already documents ("kind=session
// excluded by default... pass it explicitly to reach session records").
//
// v1 scope: a flat, sortable table (title/workspace/author/created, plus
// body when touch recorded one — usually a cwd). The "which tasks/plans
// were worked in" rollup (work_link's reverse `worked_in` lookup) landed
// as its own page (the session detail, sessionDetail.js) — each
// title here links there.
//
// A panelPage (web/ui/page.js) with one panel — the filters and
// the table inside it, the count as its summary.
//
// This page is called Sittings (title, crumb,
// panel, summary 'N sittings', empty text); its address #/sessions and a
// sitting's #/sessions/:id stay. "Sessions" is the Orchestrator's word now.
//
// The page's own workspace <select> is gone — the scope is the
// filter (All = every workspace's sittings; a workspace or one of its repos = that
// workspace's; a sitting record carries no repo). The scope chip in the header says which,
// and the router re-renders the page when it changes.
//
// The Agent sessions panel (agentSessionsPanel below).
// It is no longer on this page: views/orchestratorSessions.js mounts it at
// #/orchestrator/sessions (Orchestrator › Sessions), and render() here draws the sittings
// only, with one line for an admin saying where the table went. The panel itself is unchanged.
// It lists the sessions Kaarne itself spawned (/api/agent-sessions,
// the Orchestrator's rows, not the sittings above) with a Select mode for clearing them out
// in bulk: rule chips (Stale ★, Exited/killed, Older than 24 h / 7 d, By plan, By role,
// Lineage — ANDed, and a chip change REPLACES the ticks), per-row checkboxes with
// shift-click ranges, a sticky strip 'N selected · Delete · Clear', ONE confirm that lists
// the count and every row that will be skipped and why (still running, running successor,
// running descendant, held worktree), then the per-id DELETE route in a bounded batch (3 at
// a time, each row re-read just before its delete) with one progress notice that becomes
// the one result notice. Never ?force, never ?lineage / ?subtree. The rules, the skip
// prediction and the batch live in ui/selectMode.js (unit-tested); this file draws them.
//
// The panel's own "Group by
// None | Org chart" (groupControl below; its own per-browser key, None is the default and is today's table). It is a node
// the PAGE puts in the panel's header (orchestratorSessions.js: the panel def's `actions`), never in the panel body: the
// body under None, and under every state in which no chart governs, is the very DOM that
// web/graphByOrgNoChart.test.mjs pins. "Org chart" is disabled with a tooltip until a chart governs the rows listed;
// a stored 'org' then reads as None and is not rewritten. Under Org chart the table is carved by the org grouping model
// (boardOrgGroups.js) with the chart-node header (orgGroupHead.js): per chart its chart line, then each node's header row
// (indented by chart depth, folded on its chevron — per panel, not stored; a node nobody sits on stays folded), the node's
// rows flat under it with a 'Reports to' column (the '↑ lead' chip), Unassigned last; the rows of a workspace no chart
// governs follow under one plain line, as today. The charts are read with the loader (orgChartLoader.js), on its
// cadence (never polled). Select mode is unchanged — the rows it acts on, the rule chips (By role stays a tick rule), the
// skips and the batch — and gains one thing: a node header's checkbox (selectMode groupBox) ticks exactly the node's rows.

import { api } from '../api.js';
import { el, replace, fmtAgo, badge } from '../dom.js';
import { sessionStateOf, sessionStateKey } from '../ui/sessionStateWords.js'; // The one state -> word table
import { panelPage } from '../ui/page.js';
import { dataTable } from '../ui/list.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { mountPage } from './workPagePanels.js';
import { scopeWorkspace } from '../ui/scope.js';
import { currentScope, scopeWords } from '../ui/scopeRows.js';
import {
  createSelectMode, shownInDocument, chipChoices, planOf, labelOf, deleteConfirmBody,
  STALE_SCAN_PATH, WORKTREES_PATH, PROGRESS_NOTICE_ID,
} from '../ui/selectMode.js';
import { groupByOrg } from './boardOrgGroups.js'; // The org grouping's model
import { orgGroupHead, orgChartLine } from './orgGroupHead.js'; // The one chart-node header
import { createOrgChartLoader, orgPlacements, orgChartReads } from './orgChartLoader.js'; // The chart loader
import { readKey, writeKey } from '../ui/prefs.js';

// The shared Select-mode pieces keep their old home for importers (the tests, the Settings page).
export { deleteConfirmBody, STALE_SCAN_PATH, WORKTREES_PATH, PROGRESS_NOTICE_ID };

const SORTS = [
  { key: 'newest', label: 'Newest', cmp: (a, b) => (a.createdAt < b.createdAt ? 1 : -1) },
  { key: 'oldest', label: 'Oldest', cmp: (a, b) => (a.createdAt > b.createdAt ? 1 : -1) },
  { key: 'title', label: 'Title (A-Z)', cmp: (a, b) => a.title.localeCompare(b.title) },
];

const COLUMNS = [
  {
    label: 'Session',
    render: (r) => el('span', {},
      el('a', { href: `#/sessions/${encodeURIComponent(r.id)}` }, r.title),
      r.body ? el('div', { class: 'muted mono' }, r.body) : null),
  },
  { label: 'Workspace', render: (r) => (r.workspace ? el('span', { class: 'mono' }, r.workspace) : el('span', { class: 'muted' }, '—')) },
  { label: 'Author', render: (r) => el('span', { class: 'mono' }, r.author ?? '—') },
  { label: 'Started', render: (r) => el('span', { title: r.createdAt ?? '' }, fmtAgo(r.createdAt)) },
];

// --- Agent sessions: the maintenance panel ----------------

export const AGENT_LIST_PATH = '/api/agent-sessions?workspace=all&includeQuick=1';
const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

// Newest activity first; a running row has no closedAt and sorts by its last update.
const byRecent = (a, b) => String(b.closedAt ?? b.updatedAt ?? '').localeCompare(String(a.closedAt ?? a.updatedAt ?? ''));

// --- "Group by None | Org chart" -----------------------------------------------------------------------------

export const AGENT_GROUP_KEY = 'kaarne.agentSessions.groupBy';
export const AGENT_GROUPS = ['none', 'org'];
const AGENT_GROUP_LABEL = { none: 'None', org: 'Org chart' };
function loadAgentGroupBy() {
  try { const v = readKey(AGENT_GROUP_KEY); return AGENT_GROUPS.includes(v) ? v : 'none'; } catch { return 'none'; }
}
function saveAgentGroupBy(g) {
  try { writeKey(AGENT_GROUP_KEY, g); } catch { /* storage full/disabled -- the grouping stays for this page view */ }
}
const PRE_CHART_NOTE = 'from before the chart';
const PRE_CHART_TITLE = 'Launched before the chart: the launch gate counts it on this node';

/**
 * The grouped table's layout (pure): `shown` = the rows the table lists (scope applied, newest first), `groups` =
 * groupByOrg(shown, …). Returns { blocks: [{ group, nodes: [{ node, rows: [{ row, entry, member }] }] }], rest: [row] }.
 * A node's rows are the model's entries in its order, each followed by the other iterations of its lineage that are
 * listed (member: true, newest first; the model folds them into their head, the table lists every row it can delete);
 * `row` is always the listed row itself. `rest` = the rows no chart draws (a workspace no chart governs), newest first.
 * Every listed row is in exactly one place.
 */
export function orgTableLayout(shown, groups) {
  const list = Array.isArray(shown) ? shown : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const used = new Set();
  const blocks = [];
  for (const g of groups ?? []) {
    const nodes = [];
    for (const n of g.unassigned ? [...g.nodes, g.unassigned] : g.nodes) {
      const rows = [];
      for (const e of n.entries) {
        const head = byId.get(e.row.sessionId);
        if (!head || used.has(head.sessionId)) continue;
        used.add(head.sessionId);
        rows.push({ row: head, entry: e, member: false });
        const members = (e.row.lineage?.memberIds ?? []).filter((id) => byId.has(id) && !used.has(id)).map((id) => byId.get(id)).sort(byRecent);
        for (const m of members) { used.add(m.sessionId); rows.push({ row: m, entry: e, member: true }); }
      }
      nodes.push({ node: n, rows });
    }
    blocks.push({ group: g, nodes });
  }
  return { blocks, rest: list.filter((r) => !used.has(r.sessionId)) };
}

/**
 * The Agent sessions panel. Returns { mount(body), reload() }. `onSummary(text)` sets the
 * panel's header line. No timer: it loads on mount, on entering Select mode and after a
 * batch. `deps` lets the tests swap the dialog and the clock.
 */
export function agentSessionsPanel(ctx, { onSummary = () => {}, deps = {} } = {}) {
  const now = deps.now ?? (() => Date.now());
  const scope = currentScope(ctx);
  const scopedWs = scopeWorkspace(scope);
  const scopedRepo = scope?.kind === 'repo' ? scope.repo : null;

  let rows = null;          // every agent session (all workspaces: descendants may sit elsewhere)
  let loadError = null;
  let body = null;
  // The grouping. drawnIds = the row ids in the order the grouped table draws them (shift-click ranges), null when
  // the table is today's (then the ranges follow the list order, as before).
  let groupBy = loadAgentGroupBy();
  const folded = new Set(); // NodeGroup keys folded in this panel (not stored)
  let drawnIds = null;
  let controlSig = null;
  const groupControl = el('div', { class: 'sm-group-toggle', role: 'group', 'aria-label': 'Group by' });
  const orgLoader = createOrgChartLoader({ ...orgChartReads(), onChange: () => { paintGroupControl(); draw(); } });

  const inScope = (r) => (!scopedWs || r.workspaceSlug === scopedWs) && (!scopedRepo || r.repo?.repoKey === scopedRepo);
  const shownRows = () => (rows ?? []).filter(inScope).sort(byRecent);

  async function loadRows() {
    try {
      rows = await api.get(AGENT_LIST_PATH, { fresh: true });
      if (!Array.isArray(rows)) rows = [];
      loadError = null;
    } catch (e) {
      rows = null;
      loadError = e;
    }
  }

  // The Select mode itself (state, chips, strip, checkbox, confirm, batch) is ui/selectMode.js's
  // createSelectMode — shared with the Orchestrator tree; this panel hands in its rows and its repaint.
  const select = createSelectMode({
    rows: shownRows,
    known: () => rows ?? [],
    orderedIds: () => drawnIds ?? shownRows().map((r) => r.sessionId),
    redraw: () => draw(),
    isLive: () => shownInDocument(body), // a hidden pinned tab's copy of this page leaves Escape to the live tab
    afterBatch: async ({ deleted }) => {
      rows = (rows ?? []).filter((r) => !deleted.has(r.sessionId));
      await reload();
    },
    deps: { ...deps, now },
  });

  async function reload() {
    await Promise.all([loadRows(), select.selecting ? select.loadSkipInputs() : null]);
    select.prune((rows ?? []).map((r) => r.sessionId));
    draw();
  }

  // --- The Group by control and the chart reads -------------------------------------------------------

  const orgSlugs = () => (scopedWs ? [scopedWs] : []);
  const orgStatus = () => orgLoader.status(shownRows(), { slugs: orgSlugs() });
  // What the table draws: 'org' only while a chart governs the rows listed; a stored 'org' otherwise reads as None.
  const shownGroupBy = (st = orgStatus()) => (groupBy === 'org' && st.state === 'ok' ? 'org' : 'none');
  function orgButtonTitle(st) {
    const words = st.slugs.length === 1 ? st.slugs[0] : 'the workspaces in this list';
    if (st.state === 'none') return `No org chart governs ${words}. Pick or import one under Organisation.`; // ORG-M2-3
    if (st.state === 'failed') return `The org charts of ${words} could not be read.`;
    if (st.state === 'unknown') return 'Looking for an org chart…';
    return 'Order the sessions by the org chart: one block per chart, its nodes as headers, the sessions under their node.';
  }
  // Repainted only when what it shows moved (a reload that changed nothing keeps its buttons and their focus).
  function paintGroupControl() {
    const st = orgStatus();
    const shown = shownGroupBy(st);
    const sig = JSON.stringify([st.state, st.slugs, shown]);
    if (sig === controlSig) return;
    controlSig = sig;
    replace(groupControl,
      el('span', { class: 'sm-group-toggle-label muted' }, 'Group by'),
      AGENT_GROUPS.map((g) => el('button', {
        class: 'btn btn-small' + (shown === g ? ' active' : ''), type: 'button', 'data-group': g,
        'aria-pressed': shown === g ? 'true' : 'false',
        disabled: g === 'org' && st.state !== 'ok',
        title: g === 'org' ? orgButtonTitle(st) : 'One table, newest first.',
        onclick: () => selectGroupBy(g),
      }, AGENT_GROUP_LABEL[g])));
  }
  function selectGroupBy(next) {
    if (next === shownGroupBy()) return;
    if (next === 'org' && orgStatus().state !== 'ok') return; // the disabled button: nothing to pick
    groupBy = next;
    saveAgentGroupBy(groupBy);
    paintGroupControl();
    draw();
  }
  paintGroupControl();

  // --- drawing ---------------------------------------------------------------------

  // `org` (the grouped table only): { entry, leadTitle } — the row gains a 'Reports to' cell and one-line slots
  // whose full text is their title. Without it the row is exactly today's.
  function rowNode(row, skipMap, planTitles, org = null) {
    const selecting = select.selecting;
    const isOn = select.isSelected(row.sessionId);
    const skip = selecting ? skipMap.get(row.sessionId) : null;
    const plan = planOf(row);
    const iteration = row.lineageId && row.rotationIteration ? `iter ${row.rotationIteration}` : null;
    const href = `#/orchestrator/${encodeURIComponent(row.sessionId)}`;
    const role = row.role ? el('span', { class: 'sm-role' }, ' ', badge('neutral', row.role)) : null;
    const iter = iteration ? el('span', { class: 'muted sm-iter' }, ` · ${iteration}`) : null;
    const note = skip ? `kept: ${skip.text}` : (row.staleReason ?? '');
    const planText = plan ? (planTitles.get(plan) ?? plan) : null;
    return el('tr', { class: 'sm-row' + (isOn ? ' sm-row-selected' : '') + (skip ? ' sm-row-kept' : ''), 'data-session-id': row.sessionId },
      selecting ? el('td', { class: 'sm-cell-box' }, select.box(row)) : null,
      org
        ? el('td', { class: 'sm-org-name' }, el('div', { class: 'sm-org-name-line' },
          el('a', { class: 'sm-org-title', href, title: labelOf(row) }, labelOf(row)), role, iter))
        : el('td', {}, el('a', { href }, labelOf(row)), role, iter),
      org ? orgCell('sm-org-status', statusParts(row)) : el('td', {}, ...statusParts(row)),
      org ? el('td', { class: 'sm-org-reports' }, reportsTo(org)) : null,
      org && row.closedAt
        ? el('td', { class: 'sm-org-closed', title: `${fmtAgo(row.closedAt)} · ${row.closedAt}` }, fmtAgo(row.closedAt))
        : el('td', { class: org ? 'sm-org-closed' : null, title: row.closedAt ?? '' }, row.closedAt ? fmtAgo(row.closedAt) : el('span', { class: 'muted' }, '—')),
      el('td', {}, plan ? el('span', { title: org && planText !== plan ? `${planText} (${plan})` : plan }, planText) : el('span', { class: 'muted' }, '—')),
      org
        ? el('td', { class: 'muted sm-note', title: note }, skip ? el('span', { class: 'sm-kept' }, note) : note)
        : el('td', { class: 'muted sm-note' }, skip ? el('span', { class: 'sm-kept' }, `kept: ${skip.text}`) : (row.staleReason ?? '')));
  }

  // The Status cell's content: the badge, and the stale mark when the row is stale.
  function statusParts(row) {
    const st = sessionStateOf(row); // The row's state word and colour from the one mapping (ui/sessionStateWords.js)
    return [row.status ? badge(st.tone, st.word) : badge('neutral', '—'),
      row.stale === true ? el('span', { class: 'sm-stale', title: row.staleReason ?? 'stale' }, ' ★ stale') : null];
  }

  // A one-line cell (the grouped table only) that carries its whole text in its title, so the ellipsis a narrow
  // table may still cut it with never hides it.
  function orgCell(cls, parts) {
    const td = el('td', { class: cls }, ...parts);
    td.setAttribute('title', td.textContent);
    return td;
  }

  // The 'Reports to' cell — the session that launched the row, when it is listed too (the row no longer sits under
  // it), and why a session the chart does not own sits where it does.
  function reportsTo({ entry, leadTitle }) {
    const lead = entry?.leadId ? leadTitle(entry.leadId) : null;
    const why = entry?.reason ?? (entry?.bound === false ? PRE_CHART_NOTE : null);
    // one line of two slots, each cut with an ellipsis on its own and carrying its full text in its title
    return el('div', { class: 'sm-org-reports-line' },
      lead ? el('span', { class: 'sm-org-lead', title: `Launched by ${lead}` }, `↑ ${lead}`) : el('span', { class: 'muted' }, '—'),
      why ? el('span', { class: 'sm-org-note muted', title: entry.reason ?? `${PRE_CHART_NOTE} — ${PRE_CHART_TITLE}` }, why) : null);
  }

  // The rows by chart node, or null while the table is today's (None; no chart governs; the charts not read yet).
  function orgGroupsFor(shown) {
    if (shownGroupBy() !== 'org') return null;
    const charts = orgLoader.entries(shown);
    if (!charts.length) return null;
    const groups = groupByOrg(shown, charts, { placements: orgPlacements(charts) });
    return groups.length ? groups : null;
  }

  function toggleFold(key) {
    if (folded.has(key)) folded.delete(key); else folded.add(key);
    draw();
  }

  // The grouped table's body rows (ORG-M2-2 Fig B). Sets drawnIds.
  function orgBodyRows(shown, groups, skipMap, planTitles, cols) {
    const selecting = select.selecting;
    const { blocks, rest } = orgTableLayout(shown, groups);
    const titles = new Map((rows ?? []).map((r) => [r.sessionId, labelOf(r)]));
    const leadTitle = (id) => titles.get(id) ?? id;
    const out = [];
    const ids = [];
    for (const { group, nodes } of blocks) {
      out.push(el('tr', { class: 'sm-org-chartrow', 'data-chart': group.chart?.name ?? '', 'data-workspace': group.workspaceSlug ?? '' },
        el('td', { colspan: String(cols) }, orgChartLine(group))));
      const nodeTitles = new Map((group.document?.nodes ?? []).map((n) => [n.id, n.title || n.id]));
      const titleOf = (id) => nodeTitles.get(id) ?? (id === group.user?.id ? (group.user.principal || id) : id);
      for (const { node: n, rows: nodeRows } of nodes) {
        const empty = nodeRows.length === 0;
        const isFolded = !empty && folded.has(n.key);
        const needs = nodeRows.filter((x) => sessionStateKey(x.row) === 'needs-you').length; // The table's key, not raw needsInput
        const name = n.node ? (n.node.title || n.node.id) : 'Unassigned';
        const wrap = el('div', { class: 'sm-org-head' },
          orgGroupHead(n, { folded: isFolded, needs, titleOf, onToggle: empty ? null : () => toggleFold(n.key) }));
        wrap.style.setProperty('--org-depth', String(n.depth)); // CSSOM: the page's CSP has no style-src for strings
        let box = null;
        if (selecting) {
          const nodeIds = nodeRows.map((x) => x.row.sessionId);
          box = select.groupBox(nodeIds, { label: `Select the ${plural(nodeIds.length, 'session')} on ${name}` });
          // a tick on a folded node opens it: the rows it ticked are on screen
          box.addEventListener('click', () => { if (folded.delete(n.key)) draw(); });
        }
        out.push(el('tr', { class: 'sm-org-headrow' + (n.node ? '' : ' sm-org-unassigned') + (empty ? ' sm-org-empty' : ''), 'data-node': n.node ? n.node.id : 'unassigned' },
          selecting ? el('td', { class: 'sm-cell-box' }, box) : null,
          el('td', { colspan: String(selecting ? cols - 1 : cols) }, wrap)));
        if (isFolded) continue;
        for (const x of nodeRows) {
          out.push(rowNode(x.row, skipMap, planTitles, { entry: x.entry, leadTitle }));
          ids.push(x.row.sessionId);
        }
      }
    }
    if (rest.length) {
      const slugs = [...new Set(rest.map((r) => r.workspaceSlug).filter(Boolean))];
      const text = `${slugs.length ? slugs.join(', ') : 'No workspace'} · no org chart · ${plural(rest.length, 'session')}`;
      out.push(el('tr', { class: 'sm-org-restrow' },
        el('td', { colspan: String(cols) }, el('span', { class: 'sm-org-rest', title: `${text} — not ordered by a chart: newest first, as without a grouping` }, text))));
      for (const r of rest) {
        out.push(rowNode(r, skipMap, planTitles, { entry: null, leadTitle }));
        ids.push(r.sessionId);
      }
    }
    drawnIds = ids;
    return out;
  }

  function draw() {
    if (!body) return;
    if (loadError) { replace(body, errorNotice(loadError)); onSummary(''); return; }
    if (!rows) { replace(body, el('p', { class: 'muted' }, 'Loading…')); return; }
    const selecting = select.selecting;
    const shown = shownRows();
    // The chart reads follow the rows listed (the loader reads only when they moved); the control follows them.
    orgLoader.sync(shown, { details: groupBy === 'org', slugs: orgSlugs() });
    paintGroupControl();
    const orgGroups = orgGroupsFor(shown);
    drawnIds = null;
    const staleCount = shown.filter((r) => r.stale === true).length;
    const ordered = orgGroups ? ` · ordered by ${[...new Set(orgGroups.map((g) => g.chart?.name).filter(Boolean))].join(', ')}` : '';
    onSummary(`${plural(shown.length, 'agent session')}${staleCount ? ` · ${staleCount} stale` : ''}${ordered}`);
    const skipMap = selecting ? select.skips() : new Map();
    // A task-launched row carries only its plan's id; a plan-launched row anywhere in the list names it.
    const planTitles = new Map(chipChoices(rows ?? []).plans.map((p) => [p.id, p.label]));
    const head = el('div', { class: 'sm-head' },
      el('p', { class: 'field-help' },
        'Sessions kaarne launched (the Orchestrator\'s rows). Select clears them out in bulk; a delete never touches a running session, '
        + 'one with a running successor or descendant, or one whose worktree still holds work.'),
      selecting ? null : el('button', { class: 'btn btn-small sm-enter', type: 'button', disabled: !shown.length, onclick: () => { select.enter(); } }, 'Select…'));
    // The table sits in its leaf card (.sm-table-card); the empty state stays a line of text
    const table = shown.length && orgGroups
      ? el('div', { class: 'surf sm-table-card' + (selecting ? ' sm-table-card-selecting' : '') }, el('table', { class: 'sm-table sm-table-org' + (selecting ? ' sm-selecting' : '') },
        el('thead', {}, el('tr', {},
          selecting ? el('th', { class: 'sm-cell-box' }, '') : null,
          el('th', { class: 'sm-col-session' }, 'Session'), el('th', { class: 'sm-col-status' }, 'Status'), el('th', { class: 'sm-col-reports' }, 'Reports to'),
          el('th', { class: 'sm-col-closed' }, 'Closed'), el('th', { class: 'sm-col-plan' }, 'Plan'), el('th', { class: 'sm-col-note' }, selecting ? 'Delete would' : 'Note'))),
        el('tbody', {}, orgBodyRows(shown, orgGroups, skipMap, planTitles, selecting ? 7 : 6))))
      : shown.length
      ? el('div', { class: 'surf sm-table-card' + (selecting ? ' sm-table-card-selecting' : '') }, el('table', { class: 'sm-table' + (selecting ? ' sm-selecting' : '') },
        el('thead', {}, el('tr', {},
          selecting ? el('th', { class: 'sm-cell-box' }, '') : null,
          el('th', {}, 'Session'), el('th', {}, 'Status'), el('th', {}, 'Closed'), el('th', {}, 'Plan'), el('th', {}, selecting ? 'Delete would' : 'Note'))),
        el('tbody', {}, shown.map((r) => rowNode(r, skipMap, planTitles)))))
      : emptyState({ text: scopedWs ? `No agent sessions in ${scopeWords(scope)}.` : 'No agent sessions yet.' });
    replace(body,
      head,
      selecting ? select.chipBar(shown) : null,
      select.skipNote(),
      table,
      // After the table: the strip is sticky to the bottom of the viewport (style.css), so it stays
      // in reach while a long list scrolls under it.
      selecting ? select.actionStrip(shown, skipMap) : null);
  }

  return {
    mount(host) {
      body = host;
      draw();
      reload().catch(() => {});
      // The panel host unmounts this body on a collapse and on the page's teardown (the
      // router calls it on navigation); Select mode's document Escape listener must not outlive it.
      return { unmount: () => select.detach() };
    },
    reload,
    // The "Group by None | Org chart" pair. The page places it (orchestratorSessions.js: the panel's header actions);
    // the panel keeps it current. Never part of the body.
    groupControl,
    // For the tests: the panel's live state.
    get state() { return { rows, selected: new Set(select.selected), selecting: select.selecting, rules: { ...select.rules }, busy: select.busy, skipInputs: select.skipInputs, groupBy: shownGroupBy(), drawnIds }; },
  };
}

export async function render(container, ctx) {
  // The page is Sittings. The panel keeps its id ('sessions': the stored layout and the address stay).
  const pageHeader = {
    crumbs: [{ label: 'Knowledge', onClick: () => ctx.navigate('#/knowledge') }, { label: 'Sittings' }],
    title: 'Sittings',
    sub: 'Every sitting the session tool has touched — "where we left off," one row per sitting.',
  };

  let rows;
  try {
    rows = await api.get('/api/memories?kind=session');
  } catch (e) {
    const failed = panelPage({
      ctx, key: 'sessions', header: pageHeader,
      panels: [{ id: 'sessions', title: 'Sittings', noHide: true, mount(body) { replace(body, errorNotice(e)); return undefined; } }],
      v2: true,
    });
    return mountPage(container, failed);
  }

  const scope = currentScope(ctx);
  const scopedWs = scopeWorkspace(scope);
  const sortSel = el('select', { class: 'sort-select', 'aria-label': 'sort sittings' },
    SORTS.map((s) => el('option', { value: s.key }, s.label)));
  const results = el('div', { class: 'spacer-top surf' }); // The table's leaf card

  let page = null;
  function draw() {
    const shown = rows
      .filter((r) => !scopedWs || r.workspace === scopedWs)
      .sort((SORTS.find((s) => s.key === sortSel.value) ?? SORTS[0]).cmp);
    replace(results, shown.length
      ? dataTable({ columns: COLUMNS, rows: shown })
      : emptyState({ text: scopedWs ? `No sittings recorded in ${scopeWords(scope)}.` : 'No sittings recorded yet.' }));
    page?.setSummary('sessions', `${shown.length} sitting${shown.length === 1 ? '' : 's'}`);
  }
  sortSel.addEventListener('change', draw);

  // The Agent sessions panel lives at #/orchestrator/sessions (views/orchestratorSessions.js). An admin had
  // it here until then, so an admin gets one line saying where it went; this page asks /api/agent-sessions for no one.
  const moved = ctx?.state?.me?.isAdmin
    ? el('p', { class: 'field-help' }, el('a', { href: '#/orchestrator/sessions' }, 'Agent sessions moved to Orchestrator › Sessions →'))
    : null;

  page = panelPage({
    ctx, key: 'sessions', header: pageHeader,
    panels: [{
      id: 'sessions', title: 'Sittings', noHide: true,
      mount(body) {
        replace(body,
          moved,
          el('div', { class: 'form-row' },
            el('label', { class: 'field' }, el('span', {}, 'Sort'), sortSel)),
          results);
        return undefined;
      },
    }],
    v2: true, // The content card system
  });
  draw();
  return mountPage(container, page);
}
