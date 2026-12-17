// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard's Organisation page: one workspace's declared organisation as a tree
// with the user at the top, live counts per node, the question-class authority and (when the chart carries budgets) the day's
// spend. Two screens: the chart (?chart=<name>) and the no-chart default. Without ?chart= the
// page is the chart list — the header chip, four tiles, the Charts section (every chart a row that opens into a card) and
// "What governs what".
//
// Rulings that bind this file: the chart is never forced — a workspace with no default chart shows the
// plain-delegation-tree state and nothing else changes anywhere; the sidebar entry only exists once a chart does (app.js).
//
// Reads (OrgChartRoutes.hpp): GET /api/workspaces/:slug/org-charts, GET .../org-charts/:name (header, revision, parsed
// `document`, revisions, `live` = today's per-node live/sleeping/launching and the four raw token tiers), PUT .../:name/default
// (a Maintainer picks the workspace default). Questions come from GET /api/work/questions (a row's `tier`, when present).
//
// MODULE BOUNDARY (the chart editor reuses it): everything below `render` is an exported pure helper or an exported DOM builder that takes
// its data as arguments — chartTree/slotPlan/budgetUse/questionRows are DOM-free, chartBoard/nodeCard/userCard/selectedPanel/
// tiersCard/budgetCard/capsCard draw; the chart list's rows and cards are chartGroups/chartGovernsText/chartChips/
// chartLiveText (pure) and chartRow/chartCard/chartsSection (DOM). The picker widgets (the comparison table, the plan field) live in
// orgChartPicker.js.

import { api, friendlyMessage } from '../api.js';
import { el, replace, fmtAgo, notice, icon } from '../dom.js';
import { orgPanel } from './orgPanel.js';
import { pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { emptyState, errorNotice, loading } from '../ui/states.js';
import { notify } from '../ui/notices.js';
import { pageScope, pickWorkspace } from './codeScope.js';
import {
  chip, loadOrgCharts, chartSegment, chartViewLinks, turnOnTable, loadFileButton, noChartsCard, resolutionCard,
  ORG_PAGE_HASH, ORG_EDIT_HASH, ORG_FILE_HASH, LOAD_FILE_NEEDS, chartHref,
} from './orgChartPicker.js';
import { canApplyPolicies } from './settings/rolePolicyTransfer.js';
import { governs, WHY_OWN, WHY_INHERIT } from './orgGoverns.js';

// --- pure helpers -------------------------------------------------------------------------------------------------------

export const TIER_WORDS = { 1: 'routine', 2: 'design within the plan', 3: 'high risk' };
const TIER_KINDS = { 1: 'neutral', 2: 'info', 3: 'crit' };
const SLOT_CAP = 24; // a pool wider than this draws its numbers, not one square per slot
export const TIERS = ['input', 'cacheCreation', 'cacheRead', 'output'];

// The chart as a tree under the user node: { user, roots: [{ node, children: [...] }], orphans: [node] }. A node whose reportsTo
// resolves to nothing (the parser refuses it; a hand-built fixture might not) is listed in `orphans`, never dropped.
export function chartTree(doc) {
  const nodes = doc?.nodes ?? [];
  const user = doc?.user ?? { id: 'user', principal: '', rules: ['tier3'], reach: 'inbox' };
  const ids = new Set(nodes.map((n) => n.id));
  const kids = new Map();
  for (const n of nodes) kids.set(n.reportsTo, [...(kids.get(n.reportsTo) ?? []), n]);
  const seen = new Set();
  const build = (n) => {
    seen.add(n.id);
    return { node: n, children: (kids.get(n.id) ?? []).filter((c) => !seen.has(c.id)).map(build) };
  };
  const roots = (kids.get(user.id) ?? []).map(build);
  const orphans = nodes.filter((n) => !seen.has(n.id) && n.reportsTo !== user.id && !ids.has(n.reportsTo));
  return { user, roots, orphans };
}

export function liveByNode(live) {
  return new Map((live?.nodes ?? []).map((row) => [row.node, row]));
}

// One entry per slot of a node (up to SLOT_CAP): 'live' | 'sleep' | 'launch' (held), then 'free', and the slots from
// stopLaunchingAt on that nobody holds are 'res' — reserved, "the chart says stop launching here". Held beyond maxLive
// (an unassigned or over-cap session) still shows as held.
export function slotPlan(node, row) {
  const max = Math.max(0, node?.maxLive ?? 0);
  const held = ['live', 'sleep', 'launch'].flatMap((kind, i) => Array(Math.max(0, [row?.live, row?.sleeping, row?.launching][i] ?? 0)).fill(kind));
  const stopAt = node?.stopLaunchingAt ?? max;
  const slots = [...held];
  for (let i = held.length; i < max; i++) slots.push(i >= stopAt ? 'res' : 'free');
  return { slots: slots.slice(0, SLOT_CAP), held: held.length, max, truncated: slots.length > SLOT_CAP };
}

export const tierTotal = (u) => TIERS.reduce((sum, t) => sum + (Number(u?.[t]) || 0), 0);

export function fmtTokens(n) {
  const v = Number(n) || 0;
  if (v < 1000) return String(v);
  if (v < 1e6) return `${(v / 1e3).toFixed(1)} K`;
  return v < 1e9 ? `${(v / 1e6).toFixed(1)} M` : `${(v / 1e9).toFixed(1)} G`;
}

// What the day's spend of a node is against its budget; null when the node has none or the route sent no live block
// (an older server: the bar stays hidden). tokensPerDay is the all-tier sum; perDay is the worst single tier; a `per: session`
// budget reads the worst session. The level comes from the daemon's own crossings (overWarnAt/overRefuseAt) when it sent them.
export function budgetUse(node, row) {
  const b = node?.budget;
  if (!b || !row) return null;
  const shareOf = (used) => {
    if (b.tokensPerDay) return { share: tierTotal(used) / b.tokensPerDay, used: tierTotal(used), limit: b.tokensPerDay };
    const worst = TIERS.filter((t) => b.perDay?.[t]).map((t) => ({ share: (Number(used?.[t]) || 0) / b.perDay[t], used: Number(used?.[t]) || 0, limit: b.perDay[t] }));
    return worst.sort((a, c) => c.share - a.share)[0] ?? { share: 0, used: 0, limit: 0 };
  };
  const per = b.per ?? 'node';
  const subjects = per === 'session' ? (row.budget?.sessions ?? []).map((s) => s.usedToday) : [row.usedToday];
  const top = subjects.map(shareOf).sort((a, c) => c.share - a.share)[0] ?? { share: 0, used: tierTotal(row.usedToday), limit: b.tokensPerDay ?? 0 };
  const refuse = (row.budget?.overRefuseAt ?? []).length > 0 || (b.refuseAt != null && top.share >= b.refuseAt);
  const warn = (row.budget?.overWarnAt ?? []).length > 0 || (b.warnAt != null && top.share >= b.warnAt);
  return {
    per, used: top.used, limit: top.limit, share: top.share, pct: Math.min(100, Math.round(top.share * 100)),
    level: refuse ? 'refuse' : warn ? 'warn' : 'ok', total: tierTotal(row.usedToday),
  };
}

// Σ maxLive of the chart, and what is held now across it.
export function chartTotals(doc, live) {
  const by = liveByNode(live);
  const nodes = doc?.nodes ?? [];
  const held = (n) => { const r = by.get(n.id); return (r?.live ?? 0) + (r?.sleeping ?? 0) + (r?.launching ?? 0); };
  return { caps: nodes.map((n) => n.maxLive), capSum: nodes.reduce((s, n) => s + (n.maxLive ?? 0), 0), held: nodes.reduce((s, n) => s + held(n), 0) };
}

export function nodeLabel(doc, id) {
  if (id === doc?.user?.id) return doc.user.principal || id;
  return (doc?.nodes ?? []).find((n) => n.id === id)?.title || id;
}

// The tier a question row carries (an older row has none) and the node/user that rules it in this chart.
export function questionRows(doc, questions) {
  const classes = new Map((doc?.questionClasses ?? []).map((c) => [c.tier, c]));
  return (questions ?? []).filter((q) => q.status === 'open').map((q) => {
    const tier = Number(q.tier) || null;
    const cls = tier ? classes.get(tier) : null;
    const ruler = tier === 3 ? doc?.user?.id : cls?.ruledBy;
    return { id: q.question_id, title: q.title, tier, ruler: ruler ? nodeLabel(doc, ruler) : null, rulerIsUser: ruler === doc?.user?.id, tell: (cls?.tell ?? []).map((t) => nodeLabel(doc, t)), age: q.created_at };
  });
}

// --- small builders -------------------------------------------------------------------------------------------------------

const variantText = (v) => (v.maxShare != null ? `${v.key} ≤ ${Math.round(v.maxShare * 100)} %` : v.key);

function rulesText(rules) {
  const tiers = (rules ?? []).map((r) => Number(String(r).replace('tier', ''))).filter((n) => n >= 1 && n <= 3).sort();
  if (!tiers.length) return null;
  return tiers.length === 1 ? `rules tier ${tiers[0]}` : `rules tier ${tiers[0]}–${tiers[tiers.length - 1]}`;
}

function slotStrip(plan, title) {
  const wrap = el('div', { class: 'org-slots', role: 'img', 'aria-label': title });
  for (const kind of plan.slots) wrap.append(el('i', { class: `org-slot org-slot-${kind}` }));
  if (plan.truncated) wrap.append(el('span', { class: 'org-slot-more' }, `+${plan.max - plan.slots.length}`));
  return wrap;
}

function budgetBar(use) {
  const fill = el('span', { class: `org-bar-fill org-bar-${use.level}` });
  fill.style.width = `${use.pct}%`;
  return [
    el('div', { class: 'org-bar', role: 'progressbar', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': String(use.pct), 'aria-label': 'Token budget used today' }, fill),
    el('div', { class: 'org-bar-label' },
      el('span', {}, `${fmtTokens(use.used)} / ${fmtTokens(use.limit)} tok${use.per === 'session' ? ' · busiest session' : ''}`),
      el('span', {}, `${use.pct} %`)),
  ];
}

// One node. onSelect(id) when given; the node is then a button-like control.
export function nodeCard(node, row, opts = {}) {
  const { selected = false, onSelect = null, pool = false } = opts;
  const plan = slotPlan(node, row);
  const use = budgetUse(node, row);
  const head = el('div', { class: 'org-nt' }, el('span', { class: 'org-title' }, node.title || node.id), el('span', { class: 'org-count', title: 'live / max live' }, `${row?.live ?? 0} / ${node.maxLive}`));
  const chips = [
    rulesText(node.rules) ? chip(rulesText(node.rules), 'info') : null,
    (node.mayLaunch ?? []).length ? chip(`launches ${node.mayLaunch.length}`, 'neutral', node.mayLaunch.join(', ')) : null,
    node.stopLaunchingAt != null && node.stopLaunchingAt < node.maxLive ? chip(`stop at ${node.stopLaunchingAt}`, 'warn', 'the chart stops launching here; the rest is reserved') : null,
    node.maxPerParent != null ? chip(`≤ ${node.maxPerParent} per parent`, 'neutral') : null,
    node.maxChildren != null ? chip(`children ≤ ${node.maxChildren}`, 'neutral') : null,
    node.launchNeedsOkFrom ? chip(`needs ${node.launchNeedsOkFrom} OK`, 'warn') : null,
    (row?.sleeping ?? 0) > 0 ? chip(`${row.sleeping} sleeping`, 'neutral') : null,
    (row?.launching ?? 0) > 0 ? chip(`${row.launching} launching`, 'info') : null,
  ].filter(Boolean);
  const body = [
    head,
    el('div', { class: 'org-np' }, `${node.policy} · ${(node.variants ?? []).map(variantText).join(' | ') || 'any approved variant'}`),
    slotStrip(plan, `${plan.held} of ${plan.max} slots held`),
    chips.length ? el('div', { class: 'org-nr' }, chips) : null,
    ...(use ? budgetBar(use) : []),
    node.reportsTo ? el('div', { class: 'org-nq' }, 'reports to ', el('b', {}, node.reportsTo)) : null,
  ];
  const attrs = {
    class: `org-node ${pool ? 'org-pool' : 'org-lead'}${selected ? ' org-sel' : ''}${use?.level === 'refuse' ? ' org-over' : ''}`,
    'data-node': node.id,
  };
  if (onSelect) {
    Object.assign(attrs, { role: 'button', tabindex: '0', 'aria-pressed': selected ? 'true' : 'false', onclick: () => onSelect(node.id) });
    const n = el('div', attrs, ...body);
    n.addEventListener('keydown', (ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault?.(); onSelect(node.id); } });
    return n;
  }
  return el('div', attrs, ...body);
}

// The user node: the top of every chart. waiting = open questions the user must rule (tier 3 + redirects).
export function userCard(doc, opts = {}) {
  const { selected = false, onSelect = null, waiting = null } = opts;
  const u = doc.user;
  const body = [
    el('div', { class: 'org-nt' }, chip('you', 'user'), el('span', { class: 'org-title' }, u.principal || u.id), el('span', { class: 'org-count' }, u.id)),
    el('div', { class: 'org-np' }, `principal ${u.principal || '—'} · reachable via ${u.reach === 'push' ? 'Threads + push' : 'Threads'}`),
    el('div', { class: 'org-nr' }, chip('rules tier 3 · always', 'crit'), (u.rules ?? []).some((r) => r === 'tier2') ? chip('rules tier 2 here too', 'info') : chip('final say on everything', 'neutral')),
    waiting != null ? el('div', { class: 'org-nq' }, el('b', {}, `${waiting} question${waiting === 1 ? '' : 's'} waiting`)) : null,
  ];
  const attrs = { class: `org-node org-user${selected ? ' org-sel' : ''}`, 'data-node': u.id };
  if (!onSelect) return el('div', attrs, ...body);
  Object.assign(attrs, { role: 'button', tabindex: '0', 'aria-pressed': selected ? 'true' : 'false', onclick: () => onSelect(u.id) });
  const n = el('div', attrs, ...body);
  n.addEventListener('keydown', (ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault?.(); onSelect(u.id); } });
  return n;
}

// The board: nested lists with CSS connectors; at phone width the same markup folds to an indented list (style.css).
// Pools that share a parent and have no children of their own sit in one dashed group when the parent has > 1 (kept flat here:
// the connectors already say it, and the chart editor draws the same board).
export function chartBoard(doc, live, opts = {}) {
  const { selected = null, onSelect = null, waiting = null } = opts;
  const by = liveByNode(live);
  const tree = chartTree(doc);
  const drawNode = (entry) => {
    const kids = entry.children;
    const li = el('li', { class: kids.length ? 'org-has-kids' : '' },
      nodeCard(entry.node, by.get(entry.node.id), { selected: selected === entry.node.id, onSelect, pool: !kids.length }));
    if (kids.length) li.append(el('ul', {}, kids.map(drawNode)));
    return li;
  };
  const userLi = el('li', { class: tree.roots.length ? 'org-has-kids' : '' },
    userCard(doc, { selected: selected === doc.user.id, onSelect, waiting }),
    tree.roots.length ? el('ul', {}, tree.roots.map(drawNode)) : null);
  const board = el('div', { class: 'org-board' }, el('ul', { class: 'org-tree', role: 'tree' }, userLi));
  if (tree.orphans.length) board.append(notice('warning', `Not connected to the user node: ${tree.orphans.map((n) => n.id).join(', ')}`));
  return board;
}

export function legend() {
  const item = (kind, text) => el('span', {}, el('i', { class: `org-slot org-slot-${kind}` }), text);
  return el('div', { class: 'org-legend' }, item('live', 'live session'), item('sleep', 'sleeping'), item('launch', 'launching'), item('free', 'free slot (max live)'),
    item('res', 'reserved — the chart says stop launching here'));
}

export function flowsStrip(doc) {
  const flows = doc.flows ?? [];
  if (!flows.length) return null;
  return el('div', { class: 'org-flows' }, flows.map((f) => el('div', { class: 'org-flow' },
    el('em', {}, `flow at ${nodeLabel(doc, f.at)}${f.daemonAdvances ? ', daemon advances' : ''}:`),
    ...f.steps.flatMap((s, i) => [i ? '→' : null, el('span', { class: 'org-step' }, s)]).filter(Boolean))));
}

// --- cards ---------------------------------------------------------------------------------------------------------------

function kvRow(dt, ...dd) { return [el('dt', {}, dt), el('dd', {}, ...dd)]; }

export function selectedPanel(doc, live, id) {
  if (id === doc.user.id) {
    const direct = (doc.nodes ?? []).filter((n) => n.reportsTo === id).map((n) => n.title || n.id);
    return orgPanel({ key: 'selected-user',
      title: `Selected · you (${doc.user.principal || doc.user.id})`, chips: [chip('the user node', 'user')],
      body: [
        el('dl', { class: 'kv org-kv' },
          ...kvRow('Kind', `person · principal ${doc.user.principal || '—'}`),
          ...kvRow('Reports to', '— (top of the chart)'),
          ...kvRow('Direct reports', direct.join(', ') || '—'),
          ...kvRow('Rules on', chip('tier 3 · high risk', 'crit'), (doc.user.rules ?? []).includes('tier2') ? chip('tier 2', 'info') : null, el('span', { class: 'muted small' }, 'and anything a lower node redirects')),
          ...kvRow('Reach', doc.user.reach === 'push' ? 'Threads + push' : 'Threads')),
        notice('critical', 'Tier 3 never leaves this node. A chart cannot delegate it away — the parser refuses a chart that routes tier 3 elsewhere.'),
      ],
    });
  }
  const node = (doc.nodes ?? []).find((n) => n.id === id);
  if (!node) return orgPanel({ key: 'selected', title: 'Selected', body: el('p', { class: 'muted' }, 'No such node.') });
  const row = liveByNode(live).get(id);
  const use = budgetUse(node, row);
  const launches = (node.mayLaunch ?? []).map((m) => nodeLabel(doc, m));
  const reports = (doc.nodes ?? []).filter((n) => n.reportsTo === id).map((n) => n.title || n.id);
  return orgPanel({ key: 'selected',
    title: `Selected · ${node.title || node.id}`, chips: [chip(`policy ${node.policy}`, 'neutral')],
    body: [el('dl', { class: 'kv org-kv' },
      ...kvRow('Variants', ...(node.variants ?? []).length ? node.variants.map((v) => chip(variantText(v), v.key === 'codex' ? 'codex' : 'neutral')) : ['not narrowed by the chart']),
      ...kvRow('Reports to', nodeLabel(doc, node.reportsTo)),
      ...kvRow('Direct reports', reports.join(', ') || '—'),
      ...kvRow('Live', `${row?.live ?? 0} live · ${row?.sleeping ?? 0} sleeping · ${row?.launching ?? 0} launching · max ${node.maxLive}`),
      ...kvRow('Stop launching at', node.stopLaunchingAt != null ? String(node.stopLaunchingAt) : '—'),
      ...kvRow('Children cap', node.maxChildren != null ? `≤ ${node.maxChildren}` : '—', node.maxPerParent != null ? ` · ≤ ${node.maxPerParent} per parent` : ''),
      ...kvRow('May launch', launches.join(', ') || '—'),
      ...kvRow('Launch needs OK from', node.launchNeedsOkFrom ? nodeLabel(doc, node.launchNeedsOkFrom) : '—'),
      ...kvRow('Rules on', rulesText(node.rules) ?? 'asks, never rules', node.mayRedirectUp ? chip('may redirect up', 'neutral') : null),
      ...kvRow('Budget', use ? `${fmtTokens(use.used)} of ${fmtTokens(use.limit)} today (${use.pct} %)${use.per === 'session' ? ' · per session' : ''}` : (node.budget ? 'no live count yet' : 'none')),
      node.residency ? kvRow('Residency', node.residency) : [])],
  });
}

export function capsCard(doc, live) {
  const t = chartTotals(doc, live);
  return orgPanel({ key: 'caps',
    title: 'Instance headroom', chips: [chip('caps outside the chart still apply', 'neutral')],
    body: [el('dl', { class: 'kv org-kv' },
      ...kvRow('Held now', el('span', { class: 'mono' }, `${t.held} of ${t.capSum}`), el('span', { class: 'muted small' }, 'live + sleeping + launching, over the chart’s own caps')),
      ...kvRow('Chart caps', el('span', { class: 'mono' }, t.caps.join(' + ')), el('span', { class: 'muted small' }, `= ${t.capSum}`)),
      ...kvRow('Enforcement', chip(doc.enforcement === 'advise' ? 'advise · warnings only' : 'enforce at launch', doc.enforcement === 'advise' ? 'info' : 'warn'))),
    el('p', { class: 'help' }, 'The chart never raises an instance cap (Settings › Instance); it only lowers what a node may launch. The stricter one wins and the refusal names which.')],
  });
}

// The roll-up of the day's spend over every node that has a budget; null when none does or the route sent no live block.
export function budgetCard(doc, live) {
  const by = liveByNode(live);
  const rows = (doc.nodes ?? []).filter((n) => n.budget).map((n) => ({ n, use: budgetUse(n, by.get(n.id)) })).filter((r) => r.use);
  if (!rows.length) return null;
  const ceiling = rows.reduce((s, r) => s + (r.n.budget.tokensPerDay ?? Object.values(r.n.budget.perDay ?? {}).reduce((a, b) => a + (b || 0), 0)), 0);
  const spent = rows.reduce((s, r) => s + r.use.total, 0);
  const bar = el('div', { class: 'org-bar org-bar-stack', 'aria-label': 'Spend today by node' });
  rows.forEach((r, i) => {
    const seg = el('span', { class: `org-bar-fill org-seg-${i % 5}`, title: `${r.n.title || r.n.id}: ${fmtTokens(r.use.total)}` });
    seg.style.width = `${ceiling ? Math.max(0, Math.min(100, (r.use.total / ceiling) * 100)) : 0}%`;
    bar.append(seg);
  });
  return orgPanel({ key: 'budget',
    title: 'Budget · today', chips: [chip(`day ${live?.day ?? ''}`.trim(), 'neutral')],
    body: [bar,
      el('div', { class: 'org-legend' }, rows.map((r, i) => el('span', {}, el('i', { class: `org-swatch org-seg-${i % 5}` }), `${r.n.title || r.n.id} ${fmtTokens(r.use.total)}`)),
        el('span', { class: 'muted' }, `chart ceiling ${fmtTokens(ceiling)} · spent ${fmtTokens(spent)}`)),
      el('p', { class: 'help' }, 'Raw tokens, all four tiers counted. At the warn share the node’s lead is told; at the refuse share a launch under that node is refused (enforce mode).')],
  });
}

// "Who rules on what": the three tier columns from the chart's questionClasses, then the open questions with the node that
// rules each. A row with no `tier` (an older server) shows a dash.
export function tiersCard(doc, questions) {
  const classes = doc.questionClasses ?? [];
  const cols = [1, 2, 3].map((tier) => {
    const c = classes.find((x) => x.tier === tier);
    const ruler = tier === 3 ? doc.user.id : c?.ruledBy;
    return el('div', { class: 'org-tier' },
      el('h4', {}, chip(`tier ${tier}`, TIER_KINDS[tier]), c?.name || TIER_WORDS[tier],
        ruler ? el('span', { class: 'muted tiny' }, ` → ${nodeLabel(doc, ruler)} rules${(c?.tell ?? []).length ? `, ${c.tell.map((t) => nodeLabel(doc, t)).join(', ')} told` : ''}`) : null),
      c?.matches?.length ? el('ul', {}, c.matches.map((m) => el('li', {}, m))) : el('p', { class: 'help' }, 'no class declared'));
  });
  const rows = questionRows(doc, questions);
  const table = rows.length
    ? el('div', { class: 'org-tbl' }, el('table', {},
        el('thead', {}, el('tr', {}, ['Question', 'Tier', 'Routed to', 'Status'].map((h) => el('th', {}, h)))),
        el('tbody', {}, rows.map((r) => el('tr', {},
          el('td', {}, r.title),
          el('td', {}, r.tier ? chip(String(r.tier), TIER_KINDS[r.tier]) : '—'),
          el('td', {}, r.ruler ? (r.rulerIsUser ? el('b', {}, 'you') : r.ruler) : '—'),
          el('td', {}, chip(r.age ? `open · ${fmtAgo(r.age)}` : 'open', r.rulerIsUser ? 'warn' : 'neutral')))))))
    : el('p', { class: 'help' }, 'No open questions in this workspace.');
  return orgPanel({ key: 'tiers',
    title: 'Who rules on what · question classes',
    body: [el('p', { class: 'help' }, 'A question carries a tier; the chart says who may answer it.'), el('div', { class: 'org-tiers' }, cols), table],
  });
}

// --- what governs what -------------------------------------------------------
// The chart list page (no ?chart= in the address) opens on a header chip, four tiles and the section "What governs what": the
// plans grouped by the chart that governs them. Everything is computed from the pure governs(charts, plans) result (orgGoverns.js)
// and the charts' `live` blocks; a task's own chart is not counted (only the plan row carries `organisation` over HTTP).

const plural = (n, one, many = `${one}s`) => `${n} ${n === 1 ? one : many}`;
export const GOVERNS_FIRST = 3; // plans shown per group before "+ n more"
export const GOVERNS_HINT = 'plans by the chart that governs them · the list the plan page’s field cannot give';
export const GOVERNS_TASK_LINE = 'A task’s own chart is not listed here.';
export const RESOLUTION_TITLE = 'Which chart governs a piece of work';
export const PLANS_PATH = (workspace) => `/api/work/plans?workspace=${encodeURIComponent(workspace)}&status=active`; // loadGoverns' own read
export const planHref = (plan) => `#/work/plans/${encodeURIComponent(plan.plan_id)}`;
const planTitle = (plan) => String(plan?.title ?? plan?.plan_id ?? '');
const byTitle = (a, b) => planTitle(a.plan).localeCompare(planTitle(b.plan));

// Sessions held under one chart today (live + sleeping + launching over its nodes); null when the chart has no live block.
export function liveHeld(live) {
  if (!live || !Array.isArray(live.nodes)) return null;
  return live.nodes.reduce((s, r) => s + (r?.live ?? 0) + (r?.sleeping ?? 0) + (r?.launching ?? 0), 0);
}

// The header chip: { text, kind }.
export function governsChip(result) {
  const governing = result?.governing ?? [];
  const total = result?.chartCount ?? 0;
  if (total === 0) return { text: 'no chart · the plain tree', kind: 'neutral' };
  if (governing.length === 0) {
    // a failed plan read knows only the default; with none, it cannot say "in use nowhere"
    return { text: result?.partial ? `${plural(total, 'chart')} loaded` : `${plural(total, 'chart')} loaded, in use nowhere`, kind: 'neutral' };
  }
  if (governing.length === 1) return { text: `${governing[0].chart.name} governs`, kind: 'accent' };
  return { text: `${governing.length} charts govern`, kind: 'accent' };
}

// The four tiles: [{ key, label, value, note, quiet }]. liveOf(name) = that chart's live block, or null/undefined when the page has none.
export function governsTiles({ workspace, charts, result, liveOf = () => null }) {
  const list = charts ?? [];
  const governing = result?.governing ?? [];
  const byPlan = result?.byPlan ?? [];
  const partial = !!result?.partial;
  const def = list.find((c) => c.workspaceDefault) ?? null;
  const own = byPlan.filter((b) => b.why === WHY_OWN);
  const inheriting = byPlan.filter((b) => b.why === WHY_INHERIT);

  const loaded = list.length === 0 ? 'none loaded'
    : list.length === 1 && governing.length === 0 && list[0].createdAt ? `${list[0].name}, loaded ${String(list[0].createdAt).slice(0, 10)}`
      : list.map((c) => c.name).join(' · ');

  const defNote = !def ? 'the plain delegation tree is in force'
    : [def.enforcement === 'advise' ? 'advise' : 'enforce', `rev ${def.latestRevision ?? 1}`,
      partial ? null : byPlan.every((b) => b.why === WHY_INHERIT) ? 'every plan inherits it' : `${plural(inheriting.length, 'plan')} inherit${inheriting.length === 1 ? 's' : ''} it`]
      .filter(Boolean).join(' · ');

  let picks = String(own.length);
  let picksNote;
  if (list.length === 0) { picks = '0'; picksNote = 'nothing to pick'; } else if (partial) { picks = '—'; picksNote = 'the plan list could not be read'; } else if (own.length === 0) {
    picksNote = def ? `all ${plural(inheriting.length, 'active plan')} inherit the default` : list.length === 1 ? `no plan names ${list[0].name}` : 'no plan names a chart';
  } else if (own.length === 1) {
    picksNote = `${planTitle(own[0].plan)} → ${own[0].chart.name}`;
  } else {
    picksNote = `${plural(own.length, 'plan')} → ${[...new Set(own.map((b) => b.chart.name))].join(' · ')}`;
  }

  let liveValue = '0';
  let liveNote = 'every session runs on the plain tree';
  if (governing.length) {
    const parts = governing.map((g) => ({ name: g.chart.name, held: liveHeld(liveOf(g.chart.name)) }));
    const known = parts.filter((p) => p.held != null);
    liveValue = known.length ? String(known.reduce((s, p) => s + p.held, 0)) : '—';
    liveNote = parts.map((p) => `${p.held ?? '—'} on ${p.name}`).join(' · ');
  }

  return [
    { key: 'charts', label: `Charts in ${workspace}`, value: String(list.length), note: loaded },
    { key: 'default', label: 'Workspace default', value: def ? def.name : 'none', quiet: !def, note: defNote },
    { key: 'picks', label: 'Plans that pick a chart', value: picks, note: picksNote },
    { key: 'live', label: 'Live under a chart', value: liveValue, note: liveNote },
  ];
}

// The groups of "What governs what": the charts plans pick first, the workspace default last; each group's plans by title.
// [{ name, why, count, rows: [{ plan, own }] }]. Empty when nothing governs or the plan rows were not read.
export function governsGroups(result) {
  if (!result || result.partial) return [];
  const rank = { plans: 0, both: 1, default: 2 };
  return [...(result.governing ?? [])]
    .map((g, i) => ({ g, i }))
    .sort((a, b) => (rank[a.g.why] - rank[b.g.why]) || (a.i - b.i))
    .map(({ g }) => {
      const rows = (result.byPlan ?? []).filter((b) => b.chart?.name === g.chart.name).sort(byTitle).map((b) => ({ plan: b.plan, own: b.why === WHY_OWN }));
      const why = g.why === 'plans' ? 'the plan’s own pick' : g.why === 'both' ? `workspace default · picked by ${plural(g.plans.length, 'plan')}` : 'workspace default';
      return { name: g.chart.name, why, count: rows.length, rows };
    });
}

// The line that stands for the plans not shown: "+ 31 more active plans inherit engineering-v1".
export function moreText(name, rest) {
  const n = rest.length;
  if (rest.every((r) => !r.own)) return `+ ${n} more active ${n === 1 ? 'plan inherits' : 'plans inherit'} ${name}`;
  if (rest.every((r) => r.own)) return `+ ${n} more ${n === 1 ? 'plan picks' : 'plans pick'} ${name}`;
  return `+ ${n} more ${n === 1 ? 'plan' : 'plans'} under ${name}`;
}

export function governsChipNode(result) {
  const c = governsChip(result);
  return el('span', { class: 'org-gov-chip', 'data-org-chip': '' }, chip(c.text, c.kind));
}

export function governsTilesStrip(tiles) {
  return el('div', { class: 'org-tiles', 'data-org-tiles': '' }, tiles.map((t) => el('div', { class: 'org-tile', 'data-tile': t.key },
    el('div', { class: 'org-tile-k', title: t.label }, t.label),
    el('div', { class: `org-tile-v${t.quiet ? ' org-tile-quiet' : ''}`, title: t.value }, t.value),
    el('div', { class: 'org-tile-d', title: t.note }, t.note))));
}

function planRow(r) {
  const title = planTitle(r.plan);
  return el('tr', { class: 'org-gov-plan', 'data-gov-plan': r.plan.plan_id },
    el('td', { class: 'org-gov-nm' }, el('a', { href: planHref(r.plan), title }, title)),
    el('td', { class: 'org-gov-chart' }, chip(r.chart, r.own ? 'neutral' : 'accent')),
    el('td', { class: 'org-gov-why org-gov-opt' }, r.own ? 'the plan’s Organisation field' : 'inherits the workspace default'));
}

export function governsSection(groups, { first = GOVERNS_FIRST } = {}) {
  const tbody = el('tbody', {});
  for (const g of groups) {
    tbody.append(el('tr', { class: 'org-gov-group', 'data-gov-chart': g.name },
      el('td', { colspan: '3' }, el('div', { class: 'org-gov-gline' },
        el('span', { class: 'org-gov-gt' }, g.name), el('span', { class: 'org-gov-gp' }, g.why), el('span', { class: 'org-gov-gc' }, plural(g.count, 'plan'))))));
    const rows = g.rows.map((r) => ({ ...r, chart: g.name }));
    rows.slice(0, first).forEach((r) => tbody.append(planRow(r)));
    const rest = rows.slice(first);
    if (rest.length) {
      const more = el('tr', { class: 'org-gov-more' });
      const btn = el('button', { class: 'org-gov-more-btn', type: 'button', 'data-gov-more': g.name, title: 'Show every plan of this group' }, moreText(g.name, rest));
      btn.addEventListener('click', () => {
        const at = more.nextSibling;
        rest.forEach((r) => tbody.insertBefore(planRow(r), at));
        tbody.removeChild(more);
      });
      more.append(el('td', { colspan: '3' }, btn));
      tbody.append(more);
    }
  }
  return orgPanel({ key: 'governs',
    title: 'What governs what',
    body: [
      el('p', { class: 'help org-gov-hint' }, GOVERNS_HINT),
      el('div', { class: 'org-tbl org-gov-tbl' }, el('table', { class: 'org-gov-table' },
        el('thead', {}, el('tr', {}, el('th', {}, 'Plan'), el('th', {}, 'Chart'), el('th', { class: 'org-gov-opt' }, 'Why'))),
        tbody)),
      el('p', { class: 'help', 'data-org-task-line': '' }, GOVERNS_TASK_LINE),
    ],
  });
}

// --- the charts: one row per chart that opens into a card (section "Charts") ------------
// Two groups, "Governing now" and "Loaded, in use nowhere", from the pure governs(charts, plans). A row reads: name — kind · mode | what it
// governs | live / max | rev. It opens IN PLACE into a card (the plan page's .ppr-open frame and .ppr-tabs / .ppr-tab, reused as they
// are): the chips, the act (make it the workspace default / release the default: a Maintainer's), and four tabs — Chart (the chart as
// an indented list with live / max per node, and a link to the full chart view), Edit and File (links to those routes), Governs n.

export const CHARTS_HINT = 'one line per chart · a row opens into the chart, its editor, its file and what it governs';
export const PICK_NEEDS = 'Making or releasing the workspace default changes the organisation, so it needs Maintainer in this workspace.';
export const GROUP_GOVERNING = { title: 'Governing now', why: 'picked by a plan, or the workspace default' };
export const GROUP_IDLE = { title: 'Loaded, in use nowhere', why: 'changes nothing until it is picked' };
export const GROUP_UNKNOWN = { title: 'Loaded', why: 'the plan list could not be read: a plan may pick these' };
export const CHART_TABS = ['chart', 'edit', 'file', 'plans'];

// { governing: [{ chart, g }], idle: [chart], partial } — every chart exactly once, in the order of the chart list.
export function chartGroups(charts, result) {
  const list = charts ?? [];
  const by = new Map((result?.governing ?? []).map((g) => [g.chart.name, g]));
  return {
    governing: list.filter((c) => by.has(c.name)).map((c) => ({ chart: c, g: by.get(c.name) })),
    idle: list.filter((c) => !by.has(c.name)),
    partial: !!result?.partial,
  };
}

// The plan rows a chart governs (its own picks and, for the default, the plans that inherit it); null when the plans were not read.
export function governedPlans(name, result) {
  if (!result || result.partial) return null;
  return (result.byPlan ?? []).filter((b) => b.chart?.name === name).sort(byTitle);
}

// The row's "what it governs" column.
export function chartGovernsText(name, result) {
  const g = (result?.governing ?? []).find((x) => x.chart.name === name);
  if (result?.partial) return g ? 'workspace default' : '—';
  if (!g) return 'governs nothing';
  const picked = `picked by ${plural(g.plans.length, 'plan')}`;
  const inherit = g.inherits ? `${plural(g.inherits, 'plan')} inherit${g.inherits === 1 ? 's' : ''} it` : null;
  if (g.why === 'plans') return picked;
  return ['workspace default', g.why === 'both' ? picked : null, inherit].filter(Boolean).join(' · ');
}

// A chart whose newest revision the daemon refuses (the list route's `readable: false`, with `unreadableReason`) governs nothing,
// whatever its enforcement says: the banner says so in words, with the daemon's reason line by line.
export function chartUnreadable(chart) {
  return chart?.readable === false;
}

export function unreadableBanner(chart) {
  const reason = String(chart.unreadableReason ?? '').split('\n').map((l) => l.trim()).filter(Boolean);
  const banner = notice('critical',
    el('strong', {}, `Revision ${chart.latestRevision ?? '?'} cannot be read: nothing is enforced.`),
    ' ', chart.enforcement === 'advise' ? 'Nothing is advised from it either.' : 'This chart is set to enforce, and it governs nothing until a readable revision is imported.',
    ...reason.map((line) => el('div', { class: 'org-unreadable-reason' }, line)));
  banner.setAttribute('data-org-unreadable', chart.name ?? '');
  return banner;
}

// The card's chips: [{ text, kind }] — what it is for this workspace, then its mode.
export function chartChips(chart, result) {
  const g = (result?.governing ?? []).find((x) => x.chart.name === chart.name);
  const out = [];
  if (chartUnreadable(chart)) out.push({ text: 'cannot be read', kind: 'crit' });
  if (chart.workspaceDefault) out.push({ text: 'workspace default', kind: 'accent' });
  if (g?.plans?.length) out.push({ text: `picked by ${plural(g.plans.length, 'plan')}`, kind: 'neutral' });
  if (!g && !result?.partial) out.push({ text: 'in use nowhere', kind: 'neutral' });
  out.push(chart.enforcement === 'advise' ? { text: 'advise', kind: 'info' } : { text: 'enforce', kind: 'warn' });
  return out;
}

// The row's "live / max" column from one chart read: live sessions over Σ maxLive, and the nodes holding more than their max.
// { text, live, max, over } — '—' when the chart was not read, '— live / max' when the read carried no live block.
export function chartLiveText(detail) {
  const doc = detail?.document;
  if (!doc) return { text: '—', live: null, max: null, over: 0 };
  const nodes = doc.nodes ?? [];
  const max = nodes.reduce((s, n) => s + (n.maxLive ?? 0), 0);
  if (!detail.live) return { text: `— live / ${max}`, live: null, max, over: 0 };
  const by = liveByNode(detail.live);
  const live = nodes.reduce((s, n) => s + (by.get(n.id)?.live ?? 0), 0);
  const over = nodes.filter((n) => (by.get(n.id)?.live ?? 0) > (n.maxLive ?? 0)).length;
  return { text: `${live} live / ${max}${over ? ` · ${plural(over, 'node')} over` : ''}`, live, max, over };
}

// Which row is open when the list is drawn: the workspace default's, else the first row of the list.
export function openAtStart(charts, result) {
  const def = (charts ?? []).find((c) => c.workspaceDefault);
  if (def) return def.name;
  const { governing, idle } = chartGroups(charts, result);
  return governing[0]?.chart.name ?? idle[0]?.name ?? null;
}

function nodeNote(node) {
  return [
    node.stopLaunchingAt != null && node.stopLaunchingAt < node.maxLive ? `stop launching at ${node.stopLaunchingAt}` : null,
    node.maxChildren != null ? `≤ ${node.maxChildren} children` : null,
    node.maxPerParent != null ? `≤ ${node.maxPerParent} per parent` : null,
    rulesText(node.rules),
  ].filter(Boolean).join(' · ');
}

// The chart as an indented list: the user on top, every node under the node it reports to, live / max per node ('—' for the live
// count when the read carried no live block).
export function chartTreeList(doc, live) {
  const by = liveByNode(live);
  const tree = chartTree(doc);
  const u = tree.user;
  const items = [el('li', { class: 'org-ctree-li org-ctree-d0', 'data-tree-node': u.id },
    el('b', {}, u.principal || 'you'), chip('you', 'user'),
    el('span', { class: 'org-ctree-note' }, [rulesText(u.rules), `reach: ${u.reach === 'push' ? 'Threads + push' : 'Threads'}`].filter(Boolean).join(' · ')))];
  const cap = (n) => {
    const held = by.get(n.id)?.live ?? 0;
    const over = !!live && held > (n.maxLive ?? 0);
    return el('span', { class: `org-ctree-cap${over ? ' org-ctree-over' : ''}`, title: 'live / max live' }, `${live ? held : '—'} / ${n.maxLive}${over ? ' · over cap' : ''}`);
  };
  const walk = (entry, depth) => {
    const n = entry.node;
    items.push(el('li', { class: `org-ctree-li org-ctree-d${Math.min(depth, 6)}`, 'data-tree-node': n.id },
      el('b', {}, n.title || n.id), el('span', { class: 'org-ctree-id' }, n.id), el('span', { class: 'org-ctree-note' }, nodeNote(n)), cap(n)));
    entry.children.forEach((c) => walk(c, depth + 1));
  };
  tree.roots.forEach((r) => walk(r, 1));
  for (const n of tree.orphans) {
    items.push(el('li', { class: 'org-ctree-li org-ctree-d1', 'data-tree-node': n.id },
      el('b', {}, n.title || n.id), chip('not connected to the user node', 'warn'), el('span', { class: 'org-ctree-note' }), cap(n)));
  }
  return el('ul', { class: 'org-ctree', 'data-org-tree': doc.name ?? '' }, items);
}

// One row. `open` = its card is shown; onToggle() when it is clicked or Enter / Space is pressed on it.
export function chartRow({ chart, result, detail, open = false, cardId = null, onToggle = null }) {
  const governing = (result?.governing ?? []).some((g) => g.chart.name === chart.name);
  const liveText = chartLiveText(detail);
  const rest = ` — ${chart.kind || 'chart'} · ${chart.enforcement === 'advise' ? 'advise' : 'enforce'}`;
  const govText = chartGovernsText(chart.name, result);
  const row = el('div', {
    class: `org-crow${governing ? ' org-crow-on' : ''}`, role: 'button', tabindex: '0', 'data-chart-row': chart.name,
    'aria-expanded': open ? 'true' : 'false', 'aria-controls': cardId, title: `${chart.name}${rest}`,
  },
  el('span', { class: 'org-crow-ic' }, icon('org', 14)),
  el('span', { class: 'org-crow-t' }, el('b', {}, chart.name), el('span', { class: 'org-crow-rest' }, rest)),
  el('span', { class: 'org-crow-c', 'data-col': 'governs', title: govText }, govText),
  // The count and the over-cap part are two pieces, so the cell breaks between them (onto a second line) instead of cutting
  // the cause of the red off; the cell's text stays the whole wording, and its title carries it too.
  el('span', { class: `org-crow-c org-crow-x${liveText.over ? ' org-crow-over' : ''}`, 'data-col': 'live', title: `${liveText.text} (live sessions / Σ max live)` },
    ...liveText.text.split(' · ').flatMap((part, i) => [i ? ' ' : null, el('span', { class: 'org-crow-xp' }, i ? `· ${part}` : part)]).filter(Boolean)),
  el('span', { class: 'org-crow-c org-crow-w', 'data-col': 'rev' }, `rev ${chart.latestRevision ?? 1}`));
  if (onToggle) {
    row.addEventListener('click', () => onToggle());
    row.addEventListener('keydown', (ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault?.(); onToggle(); } });
  }
  return row;
}

function governsPane(name, result) {
  const rows = governedPlans(name, result);
  if (rows == null) return [el('p', { class: 'ppr-lead' }, 'The plan list could not be read, so the plans this chart governs are not known here.')];
  if (!rows.length) return [el('p', { class: 'ppr-lead' }, 'Nothing yet. A chart governs once a plan picks it or it is made the workspace default; running sessions are never touched.')];
  const own = rows.filter((b) => b.why === WHY_OWN).length;
  const inherit = rows.length - own;
  const lead = [
    own ? `${plural(own, 'plan')} pick${own === 1 ? 's' : ''} ${name}` : null,
    inherit ? `${plural(inherit, 'active plan')} name${inherit === 1 ? 's' : ''} no chart and inherit${inherit === 1 ? 's' : ''} it` : null,
  ].filter(Boolean).join(' · ');
  return [
    el('p', { class: 'ppr-lead' }, `${lead}.`),
    el('ul', { class: 'org-cplans' }, rows.map((b) => el('li', { 'data-governs-plan': b.plan.plan_id },
      el('a', { href: planHref(b.plan), title: planTitle(b.plan) }, planTitle(b.plan)),
      el('span', { class: 'org-cplans-why' }, b.why === WHY_OWN ? 'its own pick' : 'inherits')))),
  ];
}

function setHidden(node, on) {
  node.hidden = on;
  if (on) node.setAttribute('hidden', ''); else node.removeAttribute('hidden');
}

// The Chart tab's content: the indented list from one chart read (undefined = not read yet), and the way to the full chart view.
export function chartPane(chart, detail) {
  const full = el('p', { class: 'help org-cfull' }, 'The full chart view (cards with slots, budgets, who rules on what): ',
    el('a', { href: chartHref(ORG_PAGE_HASH, chart.name), 'data-org-open': 'chart' }, `open ${chart.name} full size`), '.');
  if (chartUnreadable(chart)) return [unreadableBanner(chart), full];
  if (detail === undefined) return [loading('Reading the chart…'), full];
  if (!detail?.document) return [notice('warning', 'This chart could not be read.'), full];
  return [chartTreeList(detail.document, detail.live), full];
}

// The opened card of one chart. onAct(nameOrNull): a name = make it the workspace default, null = release the default. `tab` is the
// tab shown; onTab(key) is told when another one is picked (the page keeps it across a regroup). The page repaints the chart pane
// alone (card.querySelector('[data-pane=chart]')) when a fresh read lands.
export function chartCard({ chart, result, detail, canEdit = false, tab = 'chart', id = null, onAct = null, onTab = null }) {
  const isDefault = !!chart.workspaceDefault;
  const idle = !result?.partial && !(result?.governing ?? []).some((g) => g.chart.name === chart.name);
  const act = el('button', {
    class: `btn btn-small${idle ? ' btn-primary' : ''}`, type: 'button', 'data-org-act': isDefault ? 'release' : 'make',
    onclick: () => onAct?.(isDefault ? null : chart.name),
  }, isDefault ? 'release the default' : 'make it the workspace default');
  if (!canEdit) { act.disabled = true; act.setAttribute('title', PICK_NEEDS); }
  const governed = governedPlans(chart.name, result);
  const panes = {
    chart: el('div', { class: 'ppr-pane', 'data-pane': 'chart' }, chartPane(chart, detail)),
    edit: el('div', { class: 'ppr-pane', 'data-pane': 'edit' },
      el('p', { class: 'ppr-lead' }, 'The editor: the nodes as an indented list, the question-class table and the chart’s settings. A save is a new revision; a Maintainer’s act.'),
      el('a', { class: 'btn btn-small', href: chartHref(ORG_EDIT_HASH, chart.name), 'data-org-open': 'edit' }, `Edit ${chart.name}`)),
    file: el('div', { class: 'ppr-pane', 'data-pane': 'file' },
      el('p', { class: 'ppr-lead' }, 'The chart as a file: the stored JSON, the revisions with their sha256, a line diff, Download, Load a file.'),
      el('a', { class: 'btn btn-small', href: chartHref(ORG_FILE_HASH, chart.name), 'data-org-open': 'file' }, `${chart.name} as a file`)),
    plans: el('div', { class: 'ppr-pane', 'data-pane': 'plans' }, governsPane(chart.name, result)),
  };
  const buttons = [['chart', 'Chart'], ['edit', 'Edit'], ['file', 'File'], ['plans', 'Governs']].map(([key, label]) => el('button', {
    class: 'ppr-tab', type: 'button', 'data-tab': key,
  }, label, key === 'plans' ? el('span', { class: 'ppr-n' }, governed == null ? '—' : String(governed.length)) : null));
  const show = (key) => {
    buttons.forEach((b) => b.setAttribute('aria-pressed', b.getAttribute('data-tab') === key ? 'true' : 'false'));
    for (const [k, pane] of Object.entries(panes)) setHidden(pane, k !== key);
  };
  buttons.forEach((b) => b.addEventListener('click', () => { const key = b.getAttribute('data-tab'); show(key); onTab?.(key); }));
  show(CHART_TABS.includes(tab) ? tab : 'chart');
  return el('div', { class: 'ppr-open org-ccard', id, 'data-chart-card': chart.name },
    el('div', { class: 'ppr-chead' },
      el('div', { class: 'ppr-ctitle' }, icon('org', 14), el('b', {}, chart.name)),
      el('div', { class: 'ppr-cact' }, chartChips(chart, result).map((c) => chip(c.text, c.kind)), act)),
    canEdit ? null : el('p', { class: 'help', 'data-org-pick-reason': '' }, PICK_NEEDS),
    el('div', { class: 'ppr-tabs', role: 'group', 'aria-label': `${chart.name}: views` }, buttons),
    Object.values(panes),
    // a chart in use nowhere: what its act would change (the former "Turn a chart on?" card), at the card's foot so the card reads
    // head, tabs, chart
    idle ? turnOnTable(chart.name) : null);
}

// The section: the "Load a chart file" button (a Maintainer's; data-org-charts-load — data-org-load-file stays the no-chart card's),
// the two groups, and per chart what rowFor(chart) returns (the row and its card, kept by the page so a toggle changes nothing else).
export function chartsSection({ charts, result, canLoad = false, rowFor }) {
  const { governing, idle, partial } = chartGroups(charts, result);
  const group = (key, meta, list, dot, empty) => {
    const d = el('details', { class: 'ppr-grp org-cgrp', 'data-org-group': key },
      el('summary', {}, el('span', { class: `ppr-dot${dot ? ` ${dot}` : ''}` }), el('span', {}, meta.title), el('span', { class: 'ppr-n' }, String(list.length)),
        el('span', { class: 'ppr-why' }, meta.why)),
      list.length ? list.map((c) => rowFor(c)) : el('div', { class: 'org-cempty' }, ...empty));
    // the governing group is always open; the second one only when it holds a chart
    const open = key === 'governing' || list.length > 0;
    d.open = open;
    if (open) d.setAttribute('open', '');
    return d;
  };
  const section = orgPanel({ key: 'charts',
    title: 'Charts',
    actions: [loadFileButton({ canEdit: canLoad, primary: false, attr: 'data-org-charts-load' })],
    body: [
      el('p', { class: 'help org-gov-hint' }, CHARTS_HINT),
      canLoad ? null : el('p', { class: 'help', 'data-org-charts-load-reason': '' }, LOAD_FILE_NEEDS),
      group('governing', GROUP_GOVERNING, governing.map((x) => x.chart), 'good',
        [el('b', {}, 'No chart governs'), ' The plain delegation tree is in force. Open a chart below to turn it on.']),
      group('idle', partial ? GROUP_UNKNOWN : GROUP_IDLE, idle, null, ['Every loaded chart is in use.']),
    ],
  });
  section.classList.add('org-charts');
  section.setAttribute('data-org-charts', '');
  return section;
}

// --- the page -------------------------------------------------------------------------------------------------------------

async function loadChart(slug, name) {
  return api.get(`/api/workspaces/${encodeURIComponent(slug)}/org-charts/${encodeURIComponent(name)}`, { fresh: true });
}

const hashParam = (hash, key) => new URLSearchParams(String(hash ?? '').split('?')[1] ?? '').get(key);

// What the page shows: the chart asked for (?chart=), else the workspace default, else null (the none state).
export function chartToShow(charts, asked) {
  if (asked) { const c = charts.find((x) => x.name === asked); if (c) return { chart: c, preview: !c.workspaceDefault }; }
  const def = charts.find((x) => x.workspaceDefault);
  return def ? { chart: def, preview: false } : { chart: null, preview: false };
}

export { chip };
export const POLL_MS = 20000;

// The chart view (?chart=<name> naming a chart of the workspace) is today's page with a way back to the list; anything else — no
// ?chart=, or a name the workspace does not hold — is the chart list (it ALWAYS opens on the list, never on a chart).
export function isListPage(charts, asked) {
  return !asked || !(charts ?? []).some((c) => c.name === asked);
}

export async function render(container, ctx) {
  const { workspace } = pageScope(ctx);
  const crumbs = [{ label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') }, { label: 'Organisation' }];
  const root = (...children) => el('div', { class: `${CARDS_V2_CLASSES} org-page` }, ...children);
  if (!workspace) {
    replace(container, root(pageHeader(ctx, { crumbs, title: 'Organisation' }), await pickWorkspace(ctx, { text: 'Pick a workspace — an organisation is declared per workspace.' })));
    return undefined;
  }
  const me = ctx.state?.me;
  // making / releasing the default and loading a file need Maintainer in this workspace (an admin anywhere), as the routes say
  const canEdit = canApplyPolicies(me, workspace);
  const asked = hashParam(ctx.hash, 'chart');
  let charts;
  try {
    charts = await loadOrgCharts(workspace, { strict: true });
  } catch (e) {
    replace(container, root(pageHeader(ctx, { crumbs, title: 'Organisation' }), errorNotice(e)));
    return undefined;
  }

  const listPage = isListPage(charts, asked);
  const body = el('div', { class: 'org-body' });
  const headSlot = el('div', { class: 'org-head-slot' });
  const chipSlot = el('span', { class: 'org-gov-chip-slot' });

  function paintHeader(shownName = null) {
    const header = pageHeader(ctx, listPage
      ? { crumbs, title: 'Organisation', sub: charts.length ? 'every chart of this workspace, what each one governs and how full it is — live' : 'nobody declared an organisation — the plain delegation tree is in force, and nothing needs one' }
      : { crumbs, title: shownName, sub: 'who reports to whom, how many may run, who rules on what — live' });
    if (listPage) {
      // the header chip sits right of the title; the scope chip after it keeps its place at the row's end
      const titleRow = header.querySelector('.page-title-row');
      if (titleRow) titleRow.insertBefore(chipSlot, titleRow.childNodes[1] ?? null);
      replace(headSlot, header, el('div', { class: 'org-toolbar' }, chartSegment({ active: 'chart' })));
      return;
    }
    // The chart view keeps Chart | Edit | File, and gains the way back to the list
    const back = el('a', { class: 'btn btn-small org-back', href: ORG_PAGE_HASH, 'data-org-back': '' }, '← All charts');
    replace(headSlot, header, el('div', { class: 'org-toolbar' }, back, chartSegment({ active: 'chart' }), chartViewLinks({ chart: shownName, active: 'chart' })));
  }

  // ---- the chart view: one chart, as today -------------------------------------------------------------------------------
  if (!listPage) {
    const shown = chartToShow(charts, asked);
    let selected = null;
    let detail = null;
    let questions = [];

    const paintChart = () => {
      // The newest revision, when the daemon cannot read it, has no tree to draw: the banner is the page. An older revision that is
      // shown (?revision=N) is drawn as usual under the same banner.
      const unreadable = chartUnreadable(detail.chart) ? unreadableBanner(detail.chart) : null;
      if (unreadable && (detail.revision?.revision ?? detail.chart.latestRevision) === detail.chart.latestRevision) { replace(body, unreadable); return; }
      const doc = detail.document;
      if (!doc) { replace(body, notice('warning', 'This revision’s document could not be read.')); return; }
      const rows = questionRows(doc, questions);
      const waiting = rows.filter((r) => r.rulerIsUser).length;
      selected ??= doc.user.id;
      const select = (id) => { selected = id; paintChart(); };
      const head = el('div', { class: 'org-head' },
        chip(doc.enforcement === 'advise' ? 'advise · warnings only' : 'enforce at launch', doc.enforcement === 'advise' ? 'info' : 'warn'),
        chip(`rev ${detail.revision?.revision ?? detail.chart.latestRevision}${detail.revision?.authorId ? ` · edited by ${detail.revision.authorId}` : ''}${detail.revision?.createdAt ? ` ${fmtAgo(detail.revision.createdAt)}` : ''}`, 'neutral'),
        doc.kind ? chip(doc.kind, 'neutral') : null,
        shown.preview ? chip('preview — not the workspace default', 'warn') : null,
        detail.live ? chip(`live · day ${detail.live.day}`, 'good') : chip('no live counts', 'neutral'));
      replace(body,
        unreadable,
        head,
        chartBoard(doc, detail.live, { selected, onSelect: select, waiting }),
        legend(), flowsStrip(doc),
        el('div', { class: 'org-three' }, selectedPanel(doc, detail.live, selected), capsCard(doc, detail.live), budgetCard(doc, detail.live)),
        tiersCard(doc, questions));
    };

    const refreshChart = async () => {
      try {
        [detail, questions] = await Promise.all([
          loadChart(workspace, shown.chart.name),
          api.get(`/api/work/questions?status=open&workspace=${encodeURIComponent(workspace)}`, { fresh: true }).catch(() => []),
        ]);
        paintChart();
      } catch (e) {
        replace(body, errorNotice(e));
      }
    };

    paintHeader(shown.chart.name);
    replace(container, root(headSlot, body));
    replace(body, loading('Loading the organisation…'));
    await refreshChart();
    // Live counts: the route is read again while the page is open and visible; a quiet repaint, the selection survives.
    const pollMs = ctx.orgPollMs ?? POLL_MS;
    const timer = pollMs > 0 && typeof setInterval === 'function'
      ? setInterval(() => { if (typeof document === 'undefined' || !document.hidden) refreshChart(); }, pollMs) : null;
    return () => { if (timer) clearInterval(timer); };
  }

  // ---- the chart list --------------------------------------------------------------------------------------
  // Reads per page load: the chart list, the active plan rows ONCE (the path loadGoverns reads, so the menu's in-flight or cached
  // read is shared), and each chart once (a row's live / max needs the chart's caps and live block). Opening a row reads that chart
  // once more (its tree is drawn from a fresh count); the poll re-reads the open charts only; a pick regroups from the rows held.
  const tilesSlot = el('div', { class: 'org-tiles-slot' });
  const tailSlot = el('div', { class: 'org-tail' });
  let planRows = null;          // the active plan rows, or null (not read: no chart, or the read failed)
  const details = new Map();    // chart name -> its read (null when the read failed)
  const open = new Set();       // the names of the charts whose card is open
  const tabOf = new Map();      // chart name -> the tab its card shows
  const views = new Map();      // chart name -> { row, card } as drawn now
  let result = governs(charts, null);

  const liveOf = (name) => details.get(name)?.live ?? null;

  async function readChart(name) {
    const d = await loadChart(workspace, name).catch(() => null);
    details.set(name, d);
    return d;
  }

  function paintTiles() {
    replace(chipSlot, governsChipNode(result));
    replace(tilesSlot, governsTilesStrip(governsTiles({ workspace, charts, result, liveOf })));
  }

  function paintTail() {
    const groups = governsGroups(result);
    const section = groups.length ? governsSection(groups) : null;
    section?.setAttribute('data-org-governs', '');
    const resolution = resolutionCard({ title: RESOLUTION_TITLE });
    resolution.setAttribute('data-org-resolution', '');
    replace(tailSlot, section, resolution);
  }

  const cardIdOf = (name) => `org-chart-card-${charts.findIndex((c) => c.name === name)}`;

  // The row and its card (built once it is first opened; then kept, hidden or shown).
  function rowFor(chart) {
    const name = chart.name;
    const v = { row: null, card: null };
    views.set(name, v);
    v.row = chartRow({ chart, result, detail: details.get(name), open: open.has(name), cardId: cardIdOf(name), onToggle: () => toggle(name) });
    if (open.has(name)) v.card = buildCard(chart);
    return [v.row, v.card];
  }

  function buildCard(chart) {
    return chartCard({
      chart, result, detail: details.has(chart.name) ? details.get(chart.name) : undefined, canEdit, tab: tabOf.get(chart.name) ?? 'chart',
      id: cardIdOf(chart.name), onAct: pick, onTab: (key) => tabOf.set(chart.name, key),
    });
  }

  // A row's live column and its card's chart pane from the read held now (after a fresh read; the rest of the page is untouched).
  function repaintChart(name) {
    const v = views.get(name);
    const chart = charts.find((c) => c.name === name);
    if (!v || !chart) return;
    const fresh = chartRow({ chart, result, detail: details.get(name) });
    const col = (row) => row.querySelector('[data-col=live]');
    const was = col(v.row);
    const now = col(fresh);
    if (was && now) {
      was.className = now.className;
      was.setAttribute('title', now.getAttribute('title'));
      if (was.textContent !== now.textContent) replace(was, ...now.childNodes); // its pieces are drawn again only when the text moved
    }
    const pane = v.card?.querySelector('[data-pane=chart]');
    if (pane) replace(pane, ...chartPane(chart, details.get(name)));
  }

  // Opening or closing a row is a DOM change: its card is inserted after it (built on the first open) or hidden; an open reads that
  // chart once (its tree from a fresh count). Nothing else on the page is drawn again.
  async function toggle(name) {
    const v = views.get(name);
    const chart = charts.find((c) => c.name === name);
    if (!v || !chart) return;
    if (open.has(name)) {
      open.delete(name);
      v.row.setAttribute('aria-expanded', 'false');
      if (v.card) setHidden(v.card, true);
      return;
    }
    open.add(name);
    v.row.setAttribute('aria-expanded', 'true');
    if (!v.card) {
      v.card = buildCard(chart);
      v.row.parentNode?.insertBefore(v.card, v.row.nextSibling);
    } else {
      setHidden(v.card, false);
    }
    await readChart(name);
    repaintChart(name);
  }

  function paintCharts() {
    views.clear();
    if (!charts.length) {
      replace(body, el('div', { class: 'org-grid org-grid-one' }, noChartsCard({ canEdit })));
      return;
    }
    replace(body, chartsSection({ charts, result, canLoad: canEdit, rowFor }));
  }

  async function pick(name) {
    // `name` null = release the default (the plain tree); a name = make it the workspace default. A Maintainer's act.
    const target = name ?? charts.find((c) => c.workspaceDefault)?.name;
    if (!target || !canEdit) return;
    try {
      await api.put(`/api/workspaces/${encodeURIComponent(workspace)}/org-charts/${encodeURIComponent(target)}/default`, { default: name != null });
      notify(name ? `${name} is now the default organisation.` : 'Back to the plain delegation tree.', { variant: 'success', id: 'org-pick' });
      charts = await loadOrgCharts(workspace, { strict: true });
      // the list regroups from the plan rows already held; the chart acted on stays open, on the tab it showed
      result = governs(charts, charts.length ? planRows : null);
      open.add(target);
      paintCharts();
      paintTiles();
      paintTail();
    } catch (e) {
      notify(friendlyMessage(e), { variant: 'critical', id: 'org-pick' });
    }
  }

  paintHeader();
  replace(container, root(headSlot, tilesSlot, body, tailSlot));
  replace(body, loading('Loading the organisation…'));
  if (charts.length) {
    await Promise.all([
      api.get(PLANS_PATH(workspace)).then((rows) => { planRows = Array.isArray(rows) ? rows : null; }).catch(() => { planRows = null; }),
      ...charts.map((c) => readChart(c.name)),
    ]);
  }
  result = governs(charts, charts.length ? planRows : null);
  const first = openAtStart(charts, result);
  if (first) open.add(first);
  paintCharts();
  paintTiles();
  paintTail();

  // Live counts: the open charts are read again while the page is open and visible; their rows' live column, their trees and the
  // tiles are repainted in place (an opened tab, an opened "+ n more" and the open rows survive).
  const pollMs = ctx.orgPollMs ?? POLL_MS;
  const timer = pollMs > 0 && typeof setInterval === 'function'
    ? setInterval(async () => {
      if ((typeof document !== 'undefined' && document.hidden) || !open.size) return;
      const names = [...open];
      await Promise.all(names.map((n) => readChart(n)));
      names.forEach(repaintChart);
      paintTiles();
    }, pollMs) : null;
  return () => { if (timer) clearInterval(timer); };
}

// A heading-less empty state for callers that have a workspace but nothing to draw.
export function noChartEmpty() { return emptyState({ text: 'No organisation is declared for this workspace.' }); }
