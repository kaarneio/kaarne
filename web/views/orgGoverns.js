// SPDX-License-Identifier: AGPL-3.0-or-later
// What governs what: which org chart governs which plan, and the text of the menu's
// Organisation row. A workspace holds many charts and no chart is "selected": for a piece
// of work the first of task → plan → workspace default → none governs (docs/org-chart.md, "Resolution"). The menu no longer
// reads the chart list and no chart row says what it governs (OrgChartRoutes.cpp org_chart_row_json), so the answer is computed here,
// in the web, from two things already served: the chart list (loadOrgCharts) and the plan rows' `organisation` (GET /api/work/plans).
//
//   governs(charts, plans)       pure → { governing, idle, byPlan, partial, chartCount }
//                                  governing  [{ chart, why: 'default'|'plans'|'both', plans: [plan rows that PICK it], inherits: n }]
//                                             `inherits` = active plans that name no chart and fall to this chart as the workspace default
//                                  idle       [chart…] loaded, governing nothing
//                                  byPlan     [{ plan, chart|null, why: "the plan's own pick"|'inherits the workspace default'|'none', missing? }]
//                                             a plan naming a chart the workspace no longer holds: chart null, why 'none', `missing` = the name
//                                  partial    true when `plans` was null (not read, or the read failed): only the default is known to govern
//   orgSlot(result)              pure → 'no chart' | 'none in use' | the one governing chart's name | 'N charts' (N = charts governing)
//   loadGoverns(workspace, {fresh})   the charts, and — only when the workspace holds two charts or more or has a chart but no default —
//                                the active plan rows; cached per workspace for 60 s (the REPO_TTL_MS discipline of sideMenu.js); never throws
//
// A default chart governs (it is what every plan that picks nothing falls to), even while the workspace has no active plan. A plan that
// names a chart the workspace no longer holds is NOT counted as inheriting the default: it is listed under none, with the name.
//
// LIMIT: a task's own chart (resolution step 1) is not counted. Only the plan row carries `organisation` over HTTP
// (ApiRoutes.cpp plan row), no route serves a task's, so "in use nowhere" means "no active plan and no workspace default uses it".
//
// A failed plans read answers with the chart list alone (partial: true): the default, if any, governs; nothing else can be said, so
// orgSlot reads 'no chart', the one chart's name, or 'N charts' with N the charts loaded. A failed chart read answers like no chart and
// is not cached.

import { api } from '../api.js';
import { loadOrgCharts, defaultChart } from './orgChartPicker.js';

export const GOVERNS_TTL_MS = 60000;

export const WHY_OWN = "the plan's own pick";
export const WHY_INHERIT = 'inherits the workspace default';
export const WHY_NONE = 'none';

const ownName = (p) => (typeof p?.organisation === 'string' ? p.organisation.trim() : '');

export function governs(charts, plans) {
  const list = Array.isArray(charts) ? charts : [];
  const def = defaultChart(list);
  const byName = new Map(list.map((c) => [c.name, c]));

  if (!Array.isArray(plans)) {
    return {
      governing: def ? [{ chart: def, why: 'default', plans: [], inherits: 0 }] : [],
      idle: [],
      byPlan: [],
      partial: true,
      chartCount: list.length,
    };
  }

  const picks = new Map(list.map((c) => [c.name, []]));
  const inheritsCount = new Map(list.map((c) => [c.name, 0]));
  const byPlan = [];
  for (const plan of plans) {
    if (plan?.status !== 'active') continue;
    const named = ownName(plan);
    if (named) {
      const chart = byName.get(named);
      if (chart) {
        picks.get(named).push(plan);
        byPlan.push({ plan, chart, why: WHY_OWN });
      } else {
        byPlan.push({ plan, chart: null, why: WHY_NONE, missing: named });
      }
    } else if (def) {
      inheritsCount.set(def.name, inheritsCount.get(def.name) + 1);
      byPlan.push({ plan, chart: def, why: WHY_INHERIT });
    } else {
      byPlan.push({ plan, chart: null, why: WHY_NONE });
    }
  }

  const governing = [];
  const idle = [];
  for (const chart of list) {
    const own = picks.get(chart.name);
    const isDefault = def?.name === chart.name;
    if (!isDefault && own.length === 0) { idle.push(chart); continue; }
    const why = isDefault && own.length > 0 ? 'both' : isDefault ? 'default' : 'plans';
    governing.push({ chart, why, plans: own, inherits: inheritsCount.get(chart.name) });
  }
  return { governing, idle, byPlan, partial: false, chartCount: list.length };
}

export function orgSlot(result) {
  const r = result ?? {};
  const governing = r.governing ?? [];
  const total = r.chartCount ?? (governing.length + (r.idle?.length ?? 0));
  if (total === 0) return 'no chart';
  if (r.partial) return total === 1 ? (governing[0]?.chart.name ?? 'none in use') : `${total} charts`;
  if (governing.length === 0) return 'none in use';
  if (governing.length === 1) return governing[0].chart.name;
  return `${governing.length} charts`;
}

// --- the one cached read -----------------------------------------------------------------

const cache = new Map();    // workspace -> { result, at }
const inFlight = new Map(); // workspace -> Promise (a rebuilt menu asks again before the first read lands)

// Forgets what was read: a workspace switch's reload, a chart written, a test.
export function resetGoverns() {
  cache.clear();
  inFlight.clear();
}

async function read(workspace, fresh) {
  let charts;
  try {
    charts = await loadOrgCharts(workspace, { strict: true, fresh });
  } catch {
    return { result: governs([], null), cacheable: false };
  }
  // One default chart (or none at all): the plan rows cannot change the answer, so they are not asked for.
  if (charts.length === 0 || (charts.length === 1 && defaultChart(charts))) {
    return { result: governs(charts, null), cacheable: true };
  }
  let plans = null;
  try {
    const rows = await api.get(`/api/work/plans?workspace=${encodeURIComponent(workspace)}&status=active`, { fresh });
    if (Array.isArray(rows)) plans = rows;
  } catch { /* the chart list alone */ }
  return { result: governs(charts, plans), cacheable: true };
}

export async function loadGoverns(workspace, { fresh = false } = {}) {
  if (!workspace) return governs([], null);
  if (!fresh) {
    const hit = cache.get(workspace);
    if (hit && Date.now() - hit.at < GOVERNS_TTL_MS) return hit.result;
  }
  let pending = inFlight.get(workspace);
  if (!pending) {
    pending = read(workspace, fresh).then(({ result, cacheable }) => {
      if (cacheable) cache.set(workspace, { result, at: Date.now() });
      return result;
    }).finally(() => { inFlight.delete(workspace); });
    inFlight.set(workspace, pending);
  }
  return pending;
}
