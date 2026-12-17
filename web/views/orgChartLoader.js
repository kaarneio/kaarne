// SPDX-License-Identifier: AGPL-3.0-or-later
// The org chart loader behind "Group by → Org chart", shared by the Orchestrator board
// (the Graph and the Cockpit tree) and the Agent sessions table (views/sessions.js agentSessionsPanel).
// It was MOVED here from views/orchestratorBoard.js unchanged (createOrgChartLoader, orgPlacements); that file re-exports
// both, so its importers (web/boardTreeOrg.test.mjs) are unchanged. orgChartReads() is the pair of real reads both callers
// hand in: the Organisation page's own list read (strict, so a failed read is told apart from "no chart") and one chart
// through the same route that page reads.

import { api } from '../api.js';
import { loadOrgCharts } from './orgChartPicker.js';

export function orgChartReads() {
  return {
    listCharts: (slug) => loadOrgCharts(slug, { strict: true }),
    getChart: (slug, name) => api.get(`/api/workspaces/${encodeURIComponent(slug)}/org-charts/${encodeURIComponent(name)}`, { fresh: true }),
  };
}

// The chart loader behind "Group by → Org chart", in loadReleaseCatalog's discipline: not a feed,
// never polled, no timer. Two reads, both existing routes (OrgChartRoutes.hpp):
//   listCharts(slug)      GET /api/workspaces/:slug/org-charts — the workspace's chart header rows. Read once per workspace on
//                         screen, and again only when the set of (workspace, chart a row is bound to) changes: the control
//                         needs it under every grouping, to know whether a chart governs at all (the disabled button).
//   getChart(slug, name)  GET .../org-charts/:name — the document and today's `live` block, for the workspace default and for
//                         each chart a row on screen names. Read only when the caller asks for `details` (the org grouping
//                         is being painted): the first time, and again only when the set of (chart, node, live rows) moved —
//                         a session started, ended, fell asleep or woke — so the counts in the headers follow.
// sync() returns at once; onChange() fires when a load has landed (the board repaints, and that repaint's sync() starts the
// next load when the rows moved meanwhile). A failed read is remembered as failed, never retried per render: status() then
// says so, and entries() leaves that workspace out, so it keeps today's section.
// Exported for web/boardTreeOrg.test.mjs; the board's render() and the Agent sessions panel each make their own instance.
export function createOrgChartLoader({ listCharts, getChart, onChange = () => {} }) {
  const lists = new Map();   // slug -> [chart header] | null (the read failed)
  const details = new Map(); // `${slug}|${name}` -> { chart, document, live } | null (the read failed, or no document)
  let listSig = null;
  let detailSig = null;
  let loading = false;
  let stopped = false;

  const slugsOf = (rows, extra = []) => [...new Set([...rows.map((r) => r.workspaceSlug), ...extra].filter(Boolean))].sort();
  const boundIn = (rows, slug) => new Set(rows.filter((r) => r.workspaceSlug === slug && r.orgChartId != null).map((r) => r.orgChartId));
  // The charts of a workspace the grouping draws: its default, and every chart a row on screen is bound to.
  const wanted = (rows, slug) => {
    const ids = boundIn(rows, slug);
    return (lists.get(slug) ?? []).filter((c) => c.workspaceDefault || ids.has(c.chartId));
  };
  const detailKey = (slug, name) => `${slug}|${name}`;

  function sync(rows, { details: withDetails = false, slugs: extra = [] } = {}) {
    const slugs = slugsOf(rows, extra);
    const nextListSig = slugs.map((s) => `${s}:${[...boundIn(rows, s)].sort().join(',')}`).join('|');
    const nextDetailSig = withDetails
      ? [nextListSig, ...rows.filter((r) => r.status === 'running').map((r) => `${r.workspaceSlug}:${r.orgChartId ?? ''}:${r.orgNode ?? ''}:${r.sessionId}:${r.sleptAt ? 'z' : ''}`).sort()].join('|')
      : null;
    const due = nextListSig !== listSig || (withDetails && nextDetailSig !== detailSig);
    if (stopped || loading || !due) return false;
    loading = true;
    listSig = nextListSig;
    if (withDetails) detailSig = nextDetailSig;
    (async () => {
      await Promise.all(slugs.map((slug) => Promise.resolve().then(() => listCharts(slug))
        .then((list) => lists.set(slug, Array.isArray(list) ? list : []), () => lists.set(slug, null))));
      if (withDetails) {
        const reads = [];
        for (const slug of slugs) {
          for (const c of wanted(rows, slug)) {
            reads.push(Promise.resolve().then(() => getChart(slug, c.name)).then(
              (d) => details.set(detailKey(slug, c.name), d?.document ? { chart: d.chart ?? c, document: d.document, live: d.live ?? null } : null),
              () => details.set(detailKey(slug, c.name), null)));
          }
        }
        await Promise.all(reads);
      }
      loading = false;
      if (!stopped) onChange();
    })();
    return true;
  }

  // Does a chart govern the rows on screen? 'ok' | 'none' (every list was read, none does) | 'failed' (none does, and a
  // list could not be read) | 'unknown' (a list is not read yet, or there is no workspace on screen to ask about).
  function status(rows, { slugs: extra = [] } = {}) {
    const slugs = slugsOf(rows, extra);
    let unknown = slugs.length === 0;
    let failed = false;
    for (const slug of slugs) {
      const list = lists.get(slug);
      if (list === undefined) { unknown = true; continue; }
      if (list === null) { failed = true; continue; }
      if (wanted(rows, slug).length) return { state: 'ok', slugs };
    }
    return { state: unknown ? 'unknown' : failed ? 'failed' : 'none', slugs };
  }

  // groupByOrg's `charts` for the rows on screen. A workspace is in only when every chart it needs was read with its
  // document; otherwise it is left out whole and keeps today's section (never half a chart).
  function entries(rows) {
    const out = [];
    for (const slug of slugsOf(rows)) {
      const need = wanted(rows, slug);
      const got = need.map((c) => details.get(detailKey(slug, c.name)));
      if (!need.length || got.some((d) => !d)) continue;
      for (const d of got) out.push({ workspaceSlug: slug, chart: d.chart, document: d.document, live: d.live });
    }
    return out;
  }

  return { sync, status, entries, stop() { stopped = true; } };
}

// A session launched before the chart sits on the node the DAEMON counts it on. That placement comes with the
// chart's live block when the daemon sends it — live.nodes[].sessions[{ sessionId, bound }] — and is simply absent otherwise
// (the rows then fall to Unassigned, as boardOrgGroups says). Only the UNBOUND sessions are taken from it: a bound session
// sits on its recorded node. Only the chart a workspace's unbound rows are drawn in is read (its default, else its first).
// Exported for web/boardTreeOrg.test.mjs.
export function orgPlacements(entries) {
  const target = new Map();
  for (const e of entries ?? []) {
    const cur = target.get(e.workspaceSlug);
    if (!cur || (e.chart?.workspaceDefault && !cur.chart?.workspaceDefault)) target.set(e.workspaceSlug, e);
  }
  const out = new Map();
  for (const e of target.values()) {
    for (const n of e.live?.nodes ?? []) {
      for (const s of Array.isArray(n.sessions) ? n.sessions : []) {
        if (s?.sessionId && s.bound === false) out.set(s.sessionId, { node: n.node, bound: false });
      }
    }
  }
  return out;
}
