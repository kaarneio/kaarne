// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's "Group by → Org chart" grouping, as a PURE model
// (no DOM, no fetch, no storage), the shape of boardGroups.js's groupByRelease.
//
// groupByOrg(rows, charts, opts?) -> [ChartGroup]
//   rows    the session rows on screen (the board's own list). A row says where it sits through `workspaceSlug`,
//           `orgChartId` (numeric; null = launched before any chart), `orgNode` (the node recorded at launch, or the
//           reserved tag 'unassigned'), `parentSessionId`, `status`, `sleptAt`, `createdAt`.
//   charts  [{ workspaceSlug, chart, document, live }] — one entry per chart the caller loaded:
//             chart     the header row of GET /api/workspaces/:slug/org-charts (chartId, name, workspaceDefault, ...)
//             document  the parsed newest revision (GET .../org-charts/:name .document)
//             live      that route's `live` block ({ nodes: [{ node, live, sleeping, launching, unbound?, usedToday,
//                       budget }] }) or null
//   opts    nodeOf(row)   the placement of a row: a node id, null, or { node, bound } (bound=false marks a session the
//                         chart does not own: launched before it, counted by the daemon on `node`). Default: the
//                         recorded orgNode of a row bound to this chart.
//           placements    Map | object, sessionId -> { node, bound } — the same answer as data; wins over nodeOf.
//           showEmpty     keep nodes nobody sits on (default true; the view folds them).
//           questions     the open questions the board already holds (the attention feed's rows of GET
//                         /api/work/questions?status=open: question_id, workspace_id = the slug, status, tier, ruled_by).
//                         Counted, never fetched here; absent = every toRule is 0.
//
// ChartGroup = {
//   key,                       // `${workspaceSlug}|${chartId ?? name}`
//   workspaceSlug, chart, document, live, user,   // user = a copy of document.user plus toRule (see Questions)
//   nodes:  [NodeGroup],       // chart order: depth-first under the user, a node whose reportsTo resolves to nothing last
//   unassigned: NodeGroup | null,   // always after the nodes; null when empty
//   count,                     // every row drawn in the group, Unassigned included
// }
// NodeGroup = {
//   key, node,                 // node = the chart's node, null for Unassigned
//   depth,                     // reporting depth in the chart (a node under the user = 0)
//   level,                     // the Graph's COLUMN, see "Levels" below
//   counts: { live, sleeping, launching, unbound, shown, asleep, ready, toRule },
//                              // live / sleeping / launching are DISJOINT (live = awake). From the daemon's live block when it
//                              // sent the node, whose `live` counts the sleepers too (OrgNodeCounts: "sleeping: of those"), so
//                              // the model takes them out once (a sleeper is not counted
//                              // twice); else derived from the rows (an open row: status running or sleeping). unbound is a
//                              // part of the held ones; shown = entries.length.
//                              // asleep / ready: the node's ROWS on screen that sleep, and the ready
//                              // events (readyEventCount) held for them. toRule: open questions ruled_by the node.
//   slots,                     // orgChart.slotPlan(node, live row)
//   budget,                    // orgChart.budgetUse(node, live row) or null
//   over: { cap, warn, refuse },   // held > maxLive | budget at/over warnAt (true too when refuse) | budget at/over refuseAt
//   entries: [{ row, leadId, bound, reason? }],
//   empty,                     // entries.length === 0
// }
// entry.leadId  the row's lead (parentSessionId) when that lead is on screen too, else null — a row no longer sits under
//               its lead in this grouping, the view draws a "↑ lead" chip from it.
// entry.bound   false = the placement was not recorded at launch (an UNBOUND session); true otherwise.
// entry.reason  only in Unassigned: why the row is there.
//
// Order. Groups: the workspace of the first row, then the next one's ...; inside a workspace the default chart first,
// then the other charts in the order given. Nodes: chart order (orgChart.chartTree). Rows inside a node: by parent's launch
// time, then parent, then own launch time, then id — siblings stay together. Unassigned last. Rows are lineage-collapsed
// first (boardTree.treeOrder), so a rotated lead is one row and its workers' leadId is the head.
//
// Which group a row is in: one group per (workspace, chart). A row bound to a chart the caller passed goes to
// that chart. A row bound to no chart, or to one that was not passed, goes to the Unassigned/placement of its workspace's
// default chart; a workspace with no default chart uses the first chart some row of it is bound to. A workspace with no
// chart to use yields NO group: the caller keeps today's section for it (groupedIds(groups) says which rows were drawn).
// A chart other than the one in use appears only when a row is bound to it; the default/fallback chart appears whenever
// the workspace has a row on screen.
// A row goes to Unassigned, with a reason, when it has no node ('unassigned' tag, or none recorded), when its node is gone
// from the newest revision ("node <id> is no longer in the chart", docs/org-chart.md), or when it is bound to another
// chart than the one it falls back to. A chart edit never rewrites a recorded binding; the board only reads it.
//
// Levels (the Graph's columns). Derived from the chart DOCUMENT's reporting structure, not from role names:
//   - a root (reports to the user) is level 0;
//   - a LEAD (somebody reports to it) is its parent's level + 1;
//   - a POOL (nobody reports to it) is its parent's level + 1, except a pool under a root that also has a lead child:
//     that pool is the root's staff and shares the root's level (Planner beside the Chief);
//   - a pool whose POLICY is a checking policy (CHECK_POLICIES: verifier, investigator — the daemon's policy keys, the
//     node id and title are never read) goes one level past its working siblings — but only when the same parent has a
//     working pool, so a chart without that pairing gets no empty column.
// engineering-v1 therefore reads Chief+Planner | Overseer | Implementer+Senior | Verifier+Investigator; marketing-v1
// reads Lead | Writer | Reviewer+Researcher. An Unassigned group has level null (the view draws it as a band).
//
// Long titles: nothing here shortens, trims or escapes a title — the views truncate with an ellipsis and keep the full
// text reachable.
//
// Questions. An open question of a workspace counts where its `ruled_by` points: "user" (or the user node's own id)
// on the user of the workspace's FIRST group (its default / fallback chart: one person, counted once); a node id on the
// header of that node in the first group of the workspace whose document has it; anything else (a node of a chart not
// drawn) nowhere. A row with no ruled_by (an older daemon) counts on the user at tier 3, which never leaves the user, and
// nowhere otherwise.

import { chartTree, liveByNode, slotPlan, budgetUse } from './orgChart.js';
import { treeOrder } from './boardTree.js';

export const UNASSIGNED_TAG = 'unassigned';
export const CHECK_POLICIES = new Set(['verifier', 'investigator']);

const REASON_NO_NODE = 'launched with no node in the chart';
const REASON_PRE_CHART = 'launched before the chart; no node counted';
const REASON_NONE_RECORDED = 'no node recorded';
const reasonGone = (id) => `node ${id} is no longer in the chart`;
const reasonOtherChart = (id) => `bound to chart ${id}, which is not loaded`;
const reasonNoDocument = 'the chart document is not loaded';

// --- levels ---------------------------------------------------------------------------------------------------------------

// The chart's nodes in chart order with their depth and column: [{ node, depth, level }]. A node whose reportsTo resolves to
// nothing (chartTree's orphans) comes last at depth 0, level 0.
export function chartLevels(doc) {
  const { roots, orphans } = chartTree(doc);
  const out = [];
  const walk = (t, depth, level) => {
    out.push({ node: t.node, depth, level });
    const kids = t.children;
    const rootWithLead = depth === 0 && kids.some((k) => k.children.length > 0);
    const hasWorkingPool = kids.some((k) => k.children.length === 0 && !CHECK_POLICIES.has(k.node.policy));
    for (const k of kids) {
      const isPool = k.children.length === 0;
      let l = level + 1;
      if (isPool && rootWithLead) l = level;
      else if (isPool && CHECK_POLICIES.has(k.node.policy) && hasWorkingPool) l = level + 2;
      walk(k, depth + 1, l);
    }
  };
  for (const r of roots) walk(r, 0, 0);
  for (const n of orphans) out.push({ node: n, depth: 0, level: 0 });
  return out;
}

// --- placement ------------------------------------------------------------------------------------------------------------

function normalise(answer, fallbackBound) {
  if (answer && typeof answer === 'object') return { node: answer.node ?? null, bound: answer.bound ?? fallbackBound };
  return { node: answer ?? null, bound: fallbackBound };
}

function placementOf(row, target, opts) {
  const isBound = row.orgChartId != null;
  const given = opts.placements instanceof Map ? opts.placements.get(row.sessionId) : opts.placements?.[row.sessionId];
  if (given !== undefined) return normalise(given, isBound);
  if (opts.nodeOf) return normalise(opts.nodeOf(row), isBound);
  // The default: the node recorded at launch, on the chart the row is bound to.
  if (isBound && target.chart.chartId != null && row.orgChartId !== target.chart.chartId) return { node: null, bound: true, otherChart: row.orgChartId };
  const tag = row.orgNode;
  return { node: !tag || tag === UNASSIGNED_TAG ? null : tag, bound: isBound, tagged: tag === UNASSIGNED_TAG };
}

// --- ordering -------------------------------------------------------------------------------------------------------------

const cmp = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

function orderEntries(entries, byId) {
  const parentLaunch = (e) => (e.leadId ? String(byId.get(e.leadId)?.createdAt ?? '') : '');
  return [...entries].sort((a, b) => cmp(parentLaunch(a), parentLaunch(b))
    || cmp(a.leadId ?? '', b.leadId ?? '')
    || cmp(String(a.row.createdAt ?? ''), String(b.row.createdAt ?? ''))
    || cmp(String(a.row.sessionId), String(b.row.sessionId)));
}

// --- node groups ----------------------------------------------------------------------------------------------------------

// A row that holds a slot: the daemon's open states (agent_session_status_is_open: running | sleeping).
const isOpen = (r) => r.status === 'running' || r.status === 'sleeping';
// Asleep: the daemon's own status, or a running row that still carries sleptAt (null for a session that is not asleep).
const isAsleep = (r) => r.status === 'sleeping' || (r.status === 'running' && Boolean(r.sleptAt));

// The rows on screen that sleep, and the ready events held for them.
function sleepersOf(entries) {
  const asleep = entries.filter((e) => isAsleep(e.row));
  return { asleep: asleep.length, ready: asleep.reduce((n, e) => n + Math.max(0, Number(e.row.readyEventCount) || 0), 0) };
}

// Disjoint counts from the rows: awake and asleep (a reservation is in no row).
function derivedLive(entries) {
  const open = entries.filter((e) => isOpen(e.row));
  const sleeping = open.filter((e) => isAsleep(e.row)).length;
  return { live: open.length - sleeping, sleeping, launching: 0, unbound: 0 };
}

// Disjoint counts from the daemon's live block. Its `live` holds the sleepers too, so they are taken out ONCE here, and every
// reader (the slot strip, the cap, the header's "N live · M sleeping") adds them back exactly once.
function blockLive(liveRow) {
  const sleeping = Math.max(0, liveRow.sleeping ?? 0);
  return { live: Math.max(0, (liveRow.live ?? 0) - sleeping), sleeping, launching: Math.max(0, liveRow.launching ?? 0), unbound: liveRow.unbound ?? 0 };
}

function nodeGroup(chartKey, spec, entries, liveRow, byId, hidden = 0) {
  const { node, depth, level } = spec;
  const ordered = orderEntries(entries, byId);
  const row = liveRow ? blockLive(liveRow) : derivedLive(ordered);
  const counts = { live: row.live, sleeping: row.sleeping, launching: row.launching, unbound: row.unbound, shown: ordered.length, ...(hidden > 0 ? { hidden } : {}), ...sleepersOf(ordered), toRule: 0 };
  const held = counts.live + counts.sleeping + counts.launching;
  const budget = budgetUse(node, liveRow ?? null);
  return {
    key: `${chartKey}|${node.id}`, node, depth, level, counts,
    slots: slotPlan(node, row),
    budget,
    over: { cap: held > Math.max(0, node.maxLive ?? 0), warn: budget?.level === 'warn' || budget?.level === 'refuse', refuse: budget?.level === 'refuse' },
    entries: ordered,
    empty: ordered.length === 0,
  };
}

function unassignedGroup(chartKey, entries, byId, hidden = 0) {
  if (!entries.length) return null;
  const ordered = orderEntries(entries, byId);
  const { live, sleeping } = derivedLive(ordered);
  return {
    key: `${chartKey}|${UNASSIGNED_TAG}`, node: null, depth: 0, level: null,
    counts: { live, sleeping, launching: 0, unbound: ordered.filter((e) => !e.bound).length, shown: ordered.length, ...(hidden > 0 ? { hidden } : {}), ...sleepersOf(ordered), toRule: 0 },
    slots: null, budget: null, over: { cap: false, warn: false, refuse: false },
    entries: ordered, empty: false,
  };
}

// --- the model ------------------------------------------------------------------------------------------------------------

export function groupByOrg(rows, charts, opts = {}) {
  const showEmpty = opts.showEmpty ?? true;
  const collapsed = treeOrder(Array.isArray(rows) ? rows : []).map((e) => e.row);
  const byId = new Map(collapsed.map((r) => [r.sessionId, r]));

  const chartsByWs = new Map();
  for (const c of Array.isArray(charts) ? charts : []) {
    if (!c?.chart) continue;
    const list = chartsByWs.get(c.workspaceSlug) ?? [];
    list.push(c);
    chartsByWs.set(c.workspaceSlug, list);
  }
  const sameChart = (c, id) => id != null && c.chart.chartId === id;

  // 1. which chart does a workspace's chartless row fall back to?
  const fallbackOf = (ws) => {
    const list = chartsByWs.get(ws) ?? [];
    return list.find((c) => c.chart.workspaceDefault)
      ?? list.find((c) => collapsed.some((r) => r.workspaceSlug === ws && sameChart(c, r.orgChartId)))
      ?? null;
  };

  // 2. bucket the rows: group key -> { chart entry, rows }
  const groups = new Map();
  const order = [];
  for (const r of collapsed) {
    const list = chartsByWs.get(r.workspaceSlug);
    if (!list) continue;
    const target = list.find((c) => sameChart(c, r.orgChartId)) ?? fallbackOf(r.workspaceSlug);
    if (!target) continue;
    const key = `${r.workspaceSlug}|${target.chart.chartId ?? target.chart.name}`;
    let g = groups.get(key);
    if (!g) { g = { key, target, rows: [], hiddenRows: [] }; groups.set(key, g); order.push(g); }
    g.rows.push(r);
  }
  // The rows the board left out (opts.hidden) are placed the same way, for the "N hidden" of their
  // node; they draw nothing, and a chart none of whose rows is drawn is not made by them.
  for (const r of Array.isArray(opts.hidden) ? opts.hidden : []) {
    const list = chartsByWs.get(r.workspaceSlug);
    if (!list) continue;
    const target = list.find((c) => sameChart(c, r.orgChartId)) ?? fallbackOf(r.workspaceSlug);
    if (!target) continue;
    groups.get(`${r.workspaceSlug}|${target.chart.chartId ?? target.chart.name}`)?.hiddenRows.push(r);
  }
  // the default/fallback chart of a workspace is drawn whenever the workspace has a row; make sure it leads its workspace
  const wsRank = new Map();
  for (const r of collapsed) if (!wsRank.has(r.workspaceSlug)) wsRank.set(r.workspaceSlug, wsRank.size);
  const chartRank = (g) => (chartsByWs.get(g.target.workspaceSlug) ?? []).indexOf(g.target);
  const isLead = (g) => fallbackOf(g.target.workspaceSlug) === g.target;
  order.sort((a, b) => (wsRank.get(a.target.workspaceSlug) - wsRank.get(b.target.workspaceSlug))
    || ((isLead(b) ? 1 : 0) - (isLead(a) ? 1 : 0))
    || (chartRank(a) - chartRank(b)));

  const built = order.map((g) => buildChart(g, opts, showEmpty, byId));
  countQuestions(built, opts.questions);
  return built;
}


const USER_RULER = 'user'; // the daemon's ruled_by when no chart node rules the question (the work question row)

function countQuestions(groups, questions) {
  const firstOf = new Map(); // workspace -> its first group: the default / fallback chart leads its workspace
  for (const g of groups) if (!firstOf.has(g.workspaceSlug)) firstOf.set(g.workspaceSlug, g);
  for (const q of Array.isArray(questions) ? questions : []) {
    if (q?.status !== 'open') continue;
    const lead = firstOf.get(q.workspace_id);
    if (!lead) continue;
    const ruler = q.ruled_by ?? (Number(q.tier) === 3 ? USER_RULER : null);
    if (ruler == null) continue;
    if (ruler === USER_RULER || ruler === lead.user?.id) {
      if (lead.user) lead.user.toRule += 1;
      continue;
    }
    const node = groups.filter((g) => g.workspaceSlug === q.workspace_id)
      .map((g) => g.nodes.find((n) => n.node.id === ruler))
      .find(Boolean);
    if (node) node.counts.toRule += 1;
  }
}

function buildChart({ key, target, rows, hiddenRows }, opts, showEmpty, byId) {
  const { chart, document: doc, live } = target;
  const specs = doc ? chartLevels(doc) : [];
  const byNode = new Map(specs.map((s) => [s.node.id, s]));
  const liveRows = liveByNode(live);
  const placed = new Map(specs.map((s) => [s.node.id, []]));
  const unassigned = [];

  for (const r of rows) {
    const p = placementOf(r, target, opts);
    const entry = { row: r, leadId: r.parentSessionId && byId.has(r.parentSessionId) ? r.parentSessionId : null, bound: p.bound };
    if (p.node && byNode.has(p.node)) { placed.get(p.node).push(entry); continue; }
    entry.reason = !doc ? reasonNoDocument
      : p.otherChart != null ? reasonOtherChart(p.otherChart)
      : p.node ? reasonGone(p.node)
      : p.tagged ? REASON_NO_NODE
      : p.bound ? REASON_NONE_RECORDED
      : REASON_PRE_CHART;
    unassigned.push(entry);
  }

  const hiddenAt = new Map(); // node id (or the unassigned tag) -> how many hidden rows sit there
  for (const r of hiddenRows) {
    const p = placementOf(r, target, opts);
    const at = p.node && byNode.has(p.node) ? p.node : UNASSIGNED_TAG;
    hiddenAt.set(at, (hiddenAt.get(at) ?? 0) + 1);
  }
  const nodes = specs
    .map((s) => nodeGroup(key, s, placed.get(s.node.id), liveRows.get(s.node.id) ?? null, byId, hiddenAt.get(s.node.id) ?? 0))
    .filter((n) => showEmpty || !n.empty);
  const una = unassignedGroup(key, unassigned, byId, hiddenAt.get(UNASSIGNED_TAG) ?? 0);
  return {
    key, workspaceSlug: target.workspaceSlug, chart, document: doc ?? null, live: live ?? null, user: doc?.user ? { ...doc.user, toRule: 0 } : null,
    nodes, unassigned: una,
    count: nodes.reduce((n, g) => n + g.entries.length, 0) + (una?.entries.length ?? 0),
  };
}

// Rows in the drawn order, across groups (the keyboard walks this; the caller keeps its own section for any row missing).
export function groupedIds(groups) {
  const ids = [];
  for (const g of groups ?? []) {
    for (const n of g.nodes) for (const e of n.entries) ids.push(e.row.sessionId);
    for (const e of g.unassigned?.entries ?? []) ids.push(e.row.sessionId);
  }
  return ids;
}
