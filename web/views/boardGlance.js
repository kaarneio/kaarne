// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's glance strip and its "what governs what" line (everything ABOVE and AROUND the Sessions panel). Pure data first (the page and web/boardGlance.test.mjs read the
// same thing), then the two DOM builders. No fetch, no storage, no timer: orchestratorBoard.js hands in what it already holds
// (the store's rows, the attention derivation, the loadGoverns answers, the chart loader entries) and repaints the
// strip when one of those moved.
//
//   boardTiles(input) -> [{ key, label, value, of, detail, full?, tone: ''|'warn'|'quiet', action }]   five tiles, in order:
//     live     Live now      the board's live rows that run, "of the N rows read"; the detail is the role counts
//     needs    Needs you     the attention panel's "needs" items (the same derivation as its badge)
//     governs  Governed by   the charts governing the workspaces on screen (governs()), with their names; → Organisation
//     over     Over a cap    the chart nodes holding more slots than maxLive, from the chart documents + live blocks the org
//                            grouping's loader holds; the first by name with held / max. '—' while none is held
//     quick    Quick chats   how many quick-chat sessions the board hides (or shows); the existing toggle
//   input = {
//     read      number of rows the store read in the scope (quick chats and stale rows included)
//     live      the live rows that run (lineage-collapsed, not stale, quick chats only when shown)
//     needs     deriveAttention(...).needs
//     governs   null (not read yet) | [{ workspaceSlug, result }]  — result = orgGoverns.governs(...)
//     overCap   null (no chart document held) | overCapNodes(entries)
//     quick     { count, shown }
//   }
//   A tile's `action` is data: { href } | { panel: 'attention' } | { group: 'org' } | { quick: true } — the board maps it.
//   With no chart the two org tiles read 'no chart' and '—' ("none: no chart sets a cap"); the other three are the board's own.
//
//   roleCounts(rows)        [{ role, n }] — chain order (the shallowest depth a role is seen at), then the larger count, then the name
//   overCapNodes(entries)   [{ workspaceSlug, chart, node, title, held, max }] sorted by title — entries as createOrgChartLoader.entries
//   governingCharts(list)   [{ workspaceSlug, name, why, plans, inherits }] — flattened from the governs answers, workspace order kept
//   governsLineParts(list, { workspaces }) -> null | { count, lead, charts: [{ name, why }] }   the info line, only for two charts or more
//
// The strip uses the plan page's glance classes (.ppr-glance / .ppr-tile, style.css) as the Sessions page
// does, with .orch-glance for this page's own grid and margins (style.css). Every text slot is one line, cut with an
// ellipsis, its full text in the title.

import { el, replace } from '../dom.js';
import { liveByNode, slotPlan } from './orgChart.js';
import { ORG_PAGE_HASH } from './orgChartPicker.js';

export const SESSIONS_TABLE_HASH = '#/orchestrator/sessions'; // the Sessions page (orchestratorSessions.js SESSIONS_PAGE_HASH)
export const GLANCE_CLASS = 'orch-glance';
export const GOVERNS_LINE_CLASS = 'orch-governs-line';

const plural = (n, word, many = `${word}s`) => `${n} ${n === 1 ? word : many}`;
const NUMBER_WORD = ['None', 'One', 'Two', 'Three', 'Four', 'Five', 'Six', 'Seven', 'Eight', 'Nine', 'Ten'];
export const numberWord = (n) => NUMBER_WORD[n] ?? String(n);
const titleOf = (r) => String(r?.title ?? '').trim() || r?.sessionId || 'a session';

// --- pure ---------------------------------------------------------------------------------------------------------------

export function roleCounts(rows) {
  const by = new Map();
  for (const r of Array.isArray(rows) ? rows : []) {
    const role = String(r?.role ?? '').trim();
    const depth = Number.isFinite(r?.depth) ? r.depth : Number.MAX_SAFE_INTEGER;
    const cur = by.get(role) ?? { role, n: 0, depth };
    cur.n += 1;
    cur.depth = Math.min(cur.depth, depth);
    by.set(role, cur);
  }
  return [...by.values()]
    .sort((a, b) => a.depth - b.depth || b.n - a.n || (a.role === '') - (b.role === '') || a.role.localeCompare(b.role))
    .map(({ role, n }) => ({ role, n }));
}

const roleWords = ({ role, n }) => (role ? plural(n, role) : `${n} with no role`);

export function overCapNodes(entries) {
  const out = [];
  for (const e of Array.isArray(entries) ? entries : []) {
    const live = liveByNode(e?.live);
    for (const node of e?.document?.nodes ?? []) {
      const row = live.get(node.id);
      if (!row) continue;
      const { held, max } = slotPlan(node, row);
      if (held > max) out.push({ workspaceSlug: e.workspaceSlug, chart: e.chart?.name ?? e.document?.name ?? '', node: node.id, title: node.title || node.id, held, max });
    }
  }
  return out.sort((a, b) => a.title.localeCompare(b.title) || a.chart.localeCompare(b.chart) || a.workspaceSlug.localeCompare(b.workspaceSlug));
}

export function governingCharts(list) {
  const out = [];
  for (const { workspaceSlug, result } of Array.isArray(list) ? list : []) {
    for (const g of result?.governing ?? []) {
      out.push({ workspaceSlug, name: g.chart?.name ?? '', why: g.why, plans: g.plans?.length ?? 0, inherits: g.inherits ?? 0 });
    }
  }
  return out;
}

const chartCountOf = (list) => (Array.isArray(list) ? list : []).reduce((n, { result }) => n + (result?.chartCount ?? 0), 0);

// What a governing chart is to the workspace, in the strip's few words and in the info line's.
const shortWhy = (g) => (g.why === 'default' ? 'default' : g.why === 'both' ? `default, ${plural(g.plans, 'plan')}` : plural(g.plans, 'plan'));
const longWhy = (g) => (g.why === 'default' ? 'workspace default'
  : g.why === 'both' ? `workspace default, picked by ${plural(g.plans, 'plan')}` : `picked by ${plural(g.plans, 'plan')}`);
const chartName = (g, workspaces) => (workspaces > 1 ? `${g.workspaceSlug}/${g.name}` : g.name);

export function governsLineParts(list, { workspaces = 1 } = {}) {
  const charts = Array.isArray(list) ? list : [];
  if (charts.length < 2) return null;
  return {
    count: charts.length,
    lead: `${numberWord(charts.length)} charts govern at once: `,
    charts: charts.map((g) => ({ name: chartName(g, workspaces), why: longWhy(g) })),
  };
}

export function boardTiles({ read = 0, live = [], needs = [], governs = null, overCap = null, quick = { count: 0, shown: false } } = {}) {
  const liveRows = Array.isArray(live) ? live : [];
  const roles = roleCounts(liveRows).map(roleWords);
  const tiles = [{
    key: 'live', label: 'Live now', tone: '', value: String(liveRows.length), of: `of the ${plural(read, 'row')} read`,
    detail: roles.length ? roles.join(' · ') : 'no session is running', action: { href: SESSIONS_TABLE_HASH },
  }];

  const waiting = Array.isArray(needs) ? needs : [];
  tiles.push({
    key: 'needs', label: 'Needs you', tone: waiting.length ? 'warn' : '', value: String(waiting.length), of: '',
    detail: waiting.length ? `${titleOf(waiting[0])}${waiting.length > 1 ? ` and ${waiting.length - 1} more` : ''}` : 'no session waits for input',
    full: waiting.length ? waiting.map(titleOf).join(' · ') : undefined, action: { panel: 'attention' },
  });

  const org = { href: ORG_PAGE_HASH };
  if (!Array.isArray(governs)) {
    tiles.push({ key: 'governs', label: 'Governed by', tone: 'quiet', value: '—', of: '', detail: 'reading the charts…', action: org });
    tiles.push({ key: 'over', label: 'Over a cap', tone: 'quiet', value: '—', of: '', detail: 'reading the charts…', action: org });
  } else {
    const governing = governingCharts(governs);
    const workspaces = new Set(governing.map((g) => g.workspaceSlug)).size;
    const total = chartCountOf(governs);
    if (!governing.length) {
      tiles.push({
        key: 'governs', label: 'Governed by', tone: 'quiet', value: total ? 'none in use' : 'no chart', of: '',
        detail: total ? `${plural(total, 'chart')} loaded, none governs · Organisation` : 'the plain delegation tree · Organisation', action: org,
      });
      tiles.push({ key: 'over', label: 'Over a cap', tone: 'quiet', value: '—', of: '', detail: 'none: no chart sets a cap', action: org });
    } else {
      const names = governing.map((g) => `${chartName(g, workspaces)} ${shortWhy(g)}`);
      tiles.push({
        key: 'governs', label: 'Governed by', tone: '', value: String(governing.length), of: governing.length === 1 ? 'chart' : 'charts',
        detail: names.join(' · '), action: org,
      });
      if (!Array.isArray(overCap)) {
        tiles.push({ key: 'over', label: 'Over a cap', tone: 'quiet', value: '—', of: '', detail: 'counted under Group by → Org chart', action: { group: 'org' } });
      } else if (!overCap.length) {
        tiles.push({ key: 'over', label: 'Over a cap', tone: '', value: '0', of: 'nodes', detail: 'every node within its cap', action: { group: 'org' } });
      } else {
        const say = (o) => `${o.title} ${o.held} / ${o.max}`;
        tiles.push({
          key: 'over', label: 'Over a cap', tone: 'warn', value: String(overCap.length), of: overCap.length === 1 ? 'node' : 'nodes',
          detail: `${say(overCap[0])}${overCap.length > 1 ? ` and ${overCap.length - 1} more` : ''}`,
          full: overCap.map((o) => `${say(o)} (${o.chart})`).join(' · '), action: { group: 'org' },
        });
      }
    }
  }

  const q = quick ?? { count: 0, shown: false };
  tiles.push({
    key: 'quick', label: 'Quick chats', tone: q.count ? '' : 'quiet', value: String(q.count ?? 0), of: '',
    detail: q.shown ? 'shown · "Show quick-chat sessions" is on' : 'hidden · "Show quick-chat sessions" shows them', action: { quick: true },
  });
  return tiles;
}

// --- DOM ----------------------------------------------------------------------------------------------------------------

// A one-line slot (the plan page's rule): cut with an ellipsis, never wraps, the full text in the tooltip.
const oneLine = (text, full, cls) => el('span', { class: `ppr-tx ${cls}`, 'data-one': '', title: String(full ?? text) }, text);

const ACTION_WORD = (a) => (a?.href === ORG_PAGE_HASH ? 'open Organisation' : a?.href ? 'open the Sessions table'
  : a?.panel ? 'show the Needs you panel' : a?.group ? 'group the board by org chart' : a?.quick ? 'toggle "Show quick-chat sessions"' : '');

function tileNode(t, onAction) {
  const spoken = `${t.label}: ${t.value}${t.of ? ` ${t.of}` : ''}. ${t.detail}`.replace(/\s+/g, ' ').trim();
  const node = el('button', {
    class: `ppr-tile ppr-tile-${t.key}${t.tone ? ` ppr-tile-${t.tone}` : ''}`, type: 'button', 'data-tile': t.key,
    'aria-label': `${spoken} — ${ACTION_WORD(t.action)}`, title: t.full ? `${spoken} — ${t.full}` : spoken,
    onclick: () => onAction?.(t.action, t),
  },
  el('span', { class: 'ppr-tk' }, t.label),
  el('span', { class: 'ppr-tvrow' }, oneLine(t.value, t.value, 'ppr-tv'), t.of ? oneLine(t.of, t.of, 'ppr-of') : null),
  oneLine(t.detail, t.full ? `${t.detail} — ${t.full}` : t.detail, 'ppr-td'));
  if (t.action?.href) node.dataset.href = t.action.href;
  return node;
}

// The strip: one element for the page's life, moved between the board's geometries; update() repaints only on a change, so a
// poll that changes nothing leaves the buttons (and the focus on one of them) alone.
export function glanceStrip({ onAction } = {}) {
  const element = el('div', { class: `ppr-glance ${GLANCE_CLASS}`, role: 'group', 'aria-label': 'The board at a glance' });
  let signature = null;
  return {
    element,
    update(tiles) {
      const next = JSON.stringify(tiles);
      if (next === signature) return false;
      signature = next;
      replace(element, tiles.map((t) => tileNode(t, onAction)));
      return true;
    },
  };
}

// "Two charts govern at once: engineering-v1 (workspace default) and marketing-v1 (picked by 1 plan). One block per chart.
// what governs what →" — the line above the Sessions panel while the board is grouped by org chart.
export function governsLineNode(parts, { href = ORG_PAGE_HASH } = {}) {
  const names = [];
  parts.charts.forEach((c, i) => {
    if (i > 0) names.push(i === parts.charts.length - 1 ? ' and ' : ', ');
    names.push(el('b', {}, c.name), ` (${c.why})`);
  });
  return el('div', { class: GOVERNS_LINE_CLASS, role: 'note' },
    el('span', { class: 'orch-governs-line-glyph', 'aria-hidden': 'true' }, 'ⓘ'),
    el('span', { class: 'orch-governs-line-text' }, parts.lead, ...names, '. One block per chart. ',
      el('a', { href, class: 'orch-governs-line-link' }, 'what governs what →')));
}
