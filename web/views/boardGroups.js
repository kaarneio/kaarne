// SPDX-License-Identifier: AGPL-3.0-or-later
// The Cockpit's
// "Release → stage" grouping, as a PURE model (no DOM, no fetch, no storage).
//
// groupByRelease(rows, catalog?) -> [ReleaseGroup]
//   rows     the lineage-collapsed session rows on screen (the board's own list). Each row's
//            `release` (AgentSessionJson) is null | { goalId, tag, title, status, stageId|null,
//            stageTitle|null, stageStatus|null } — the only thing a row says about where it sits.
//   catalog  OPTIONAL: the release-shaped goal rows of GET /api/work/goals (tag, status/lifecycle,
//            ordinal, plan_counts, gates[], stagePassed[], stages[{stage_id, title, ordinal, status,
//            gates[], plans{open[]}, landed}]). A row carries no ordinals, no gates and no plan
//            counts, so the catalog is what orders the groups, adds the stages that hold no session
//            (a passed stage folds, an open one with active plans and nobody on them is the
//            board's "needs you"), and feeds the headers. Without it (not loaded yet / the route
//            failed) the groups still come out, from the rows alone, in first-seen order.
//
// ReleaseGroup = {
//   key, release: {goalId, tag, title, status} | null,   // null = the "No release" group, always last
//   goal: <the catalog row> | null,
//   folded: [{ stageId, title, ordinal, landed }],        // passed stages with no session (one fold line)
//   stages: [StageGroup],
//   count,                                                // sessions under the release
// }
// StageGroup = {
//   key, kind: 'stage' | 'lane' | 'level',
//        // stage = numbered (ordinal), lane = unnumbered (ordinal null: "∥"), level = a release's
//        // own rows ("Release level", no stage)
//   stage: { stageId, title, status, ordinal } | null,
//   entries: [{ row, depth }],                            // boardTree.treeOrder of THIS group's rows
//   passed,                                               // the stage is passed but a row still sits in it
//   idle,                                                 // open, active plans, no session
//   stageCatalog: <the catalog stage> | null,
// }
//
// Order: release ordinal (catalog) then first seen; stages by ordinal, then lanes (ordinal null) in
// catalog order, then the "Release level" group; the null release last. Inside a group the rows keep
// boardTree.treeOrder (lineage-collapsed, depth-first). A row whose parent sits in another group is a
// root of its own group (depth 0): the indent says "under this stage node", not "under a session that
// is drawn somewhere else".

import { treeOrder } from './boardTree.js';

const GATE_DONE = new Set(['green', 'ticked']);

// One gate state -> the strip's square: ok | man (ticked by hand) | bad | wait.
export function gateTone(state) {
  if (state === 'green') return 'ok';
  if (state === 'ticked') return 'man';
  if (state === 'red') return 'bad';
  return 'wait'; // unticked / unknown / anything the server adds later
}

// { done, total, squares:[{tone, title}] } over a list of gates ({state, title}).
export function gateSummaryOf(gates) {
  const list = Array.isArray(gates) ? gates : [];
  return {
    done: list.filter((g) => GATE_DONE.has(g.state)).length,
    total: list.length,
    squares: list.map((g) => ({ tone: gateTone(g.state), title: g.title ?? '' })),
  };
}

// The release gate strip: the stages' passed squares then the release's own gates.
export function releaseStrip(goal) {
  if (!goal) return { done: 0, total: 0, squares: [] };
  const stagePassed = (goal.stagePassed ?? []).map((s) => ({ state: s.state, title: `${s.title} — ${s.detail ?? ''}`.trim() }));
  return gateSummaryOf([...stagePassed, ...(goal.gates ?? [])]);
}

const num = (n) => (typeof n === 'number' && Number.isFinite(n) ? n : null);
const sessionWord = (n) => `${n} session${n === 1 ? '' : 's'}`;
export { sessionWord };

function stageFrom(catalogStage, rowRelease) {
  if (catalogStage) {
    return {
      stageId: catalogStage.stage_id,
      title: catalogStage.title,
      status: catalogStage.status,
      ordinal: num(catalogStage.ordinal),
    };
  }
  return { stageId: rowRelease.stageId, title: rowRelease.stageTitle ?? rowRelease.stageId, status: rowRelease.stageStatus ?? null, ordinal: null, unknown: true };
}

const cmpOrdinal = (a, b) => (a ?? Infinity) - (b ?? Infinity);

export function groupByRelease(rows, catalog = []) {
  const list = Array.isArray(rows) ? rows : [];
  const goals = new Map((Array.isArray(catalog) ? catalog : []).map((g) => [g.goal_id, g]));

  // 1. bucket the rows: goalId|null -> stageId|null -> rows (arrival order kept)
  const releases = new Map(); // key -> { release, goal, byStage: Map }
  const order = [];
  const bucket = (key, release) => {
    let r = releases.get(key);
    if (!r) {
      r = { key, release, goal: release ? goals.get(release.goalId) ?? null : null, byStage: new Map(), stageInfo: new Map() };
      releases.set(key, r);
      order.push(r);
    }
    return r;
  };
  for (const row of list) {
    const rel = row.release ?? null;
    const r = bucket(rel ? rel.goalId : '__none__', rel ? { goalId: rel.goalId, tag: rel.tag ?? null, title: rel.title ?? rel.goalId, status: rel.status ?? null } : null);
    const sid = rel?.stageId ?? null;
    if (!r.byStage.has(sid)) r.byStage.set(sid, []);
    r.byStage.get(sid).push(row);
    if (sid && !r.stageInfo.has(sid)) r.stageInfo.set(sid, rel);
  }

  // 2. releases the catalog knows but no row mentions are not drawn: the board lists SESSIONS.
  //    Order: catalog ordinal asc (the older release first, as the Releases page), then first seen.
  const seenAt = new Map(order.map((r, i) => [r.key, i]));
  order.sort((a, b) => {
    if (!a.release !== !b.release) return a.release ? -1 : 1; // the null release last
    const oa = num(a.goal?.ordinal);
    const ob = num(b.goal?.ordinal);
    if (oa != null || ob != null) {
      if (oa !== ob) return cmpOrdinal(oa, ob);
    }
    return seenAt.get(a.key) - seenAt.get(b.key);
  });

  return order.map((r) => buildRelease(r));
}

function buildRelease(r) {
  const catalogStages = r.goal?.stages ?? [];
  const stageGroups = [];
  const folded = [];

  // Every stage of the release, from the catalog when there is one (so a stage with no session
  // is still there), else just the ones the rows name.
  const known = new Map(); // stageId -> { stage, catalog }
  for (const s of catalogStages) known.set(s.stage_id, { stage: stageFrom(s), catalog: s });
  for (const [sid, rel] of r.stageInfo) if (!known.has(sid)) known.set(sid, { stage: stageFrom(null, rel), catalog: null });

  for (const [sid, { stage, catalog }] of known) {
    const rows = r.byStage.get(sid) ?? [];
    if (!rows.length && stage.status === 'passed') {
      folded.push({ stageId: sid, title: stage.title, ordinal: stage.ordinal, landed: num(catalog?.landed) ?? 0 });
      continue;
    }
    const activePlans = catalog?.plans?.open?.length ?? 0;
    const open = stage.status === 'open';
    // A stage with no session is drawn only when it is open (its gate is the news); a planned
    // one a session works in is drawn too, dashed "locked". The release page lists the rest.
    if (!rows.length && !(open && catalog)) continue;
    stageGroups.push({
      key: `${r.key}|${sid}`,
      kind: stage.ordinal != null ? 'stage' : 'lane',
      stage,
      stageCatalog: catalog,
      entries: treeOrder(rows),
      passed: stage.status === 'passed',
      idle: open && rows.length === 0 && activePlans > 0,
      activePlans,
      gate: catalog ? gateSummaryOf(catalog.gates) : null,
    });
  }
  // numbered stages by ordinal, then lanes in catalog (then first-seen) order
  const rank = new Map([...known.keys()].map((id, i) => [id, i]));
  stageGroups.sort((a, b) => {
    if ((a.kind === 'stage') !== (b.kind === 'stage')) return a.kind === 'stage' ? -1 : 1;
    if (a.kind === 'stage') return a.stage.ordinal - b.stage.ordinal;
    return rank.get(a.stage.stageId) - rank.get(b.stage.stageId);
  });
  folded.sort((a, b) => cmpOrdinal(a.ordinal, b.ordinal));

  const levelRows = r.byStage.get(null) ?? [];
  if (levelRows.length) {
    stageGroups.push({ key: `${r.key}|__level__`, kind: 'level', stage: null, stageCatalog: null, entries: treeOrder(levelRows), passed: false, idle: false, activePlans: 0, gate: null });
  }
  const count = stageGroups.reduce((n, g) => n + g.entries.length, 0);
  // Everything a header draws is computed here, so boardTree (which this module imports) needs no
  // import of it: plan_counts, the release strip, the fold line.
  return {
    key: r.key, release: r.release, goal: r.goal, folded, stages: stageGroups, count,
    plans: r.goal?.plan_counts ?? null,
    strip: releaseStrip(r.goal),
    foldedText: foldedText(folded),
    foldedChanges: foldedChanges(folded),
  };
}

// --- text -----------------------------------------------------------------------------------

// The Cockpit lead line in this grouping: "<tag> · stage 4 open (0 lanes) · lane ∥ open (6 lanes)".
// Passed stages and the Release-level group are not in it; a release that is not open names its
// stages by title ("v4.0.0 · Install Arc (1 lane)").
export function groupLeadLine(groups) {
  const parts = [];
  for (const g of Array.isArray(groups) ? groups : []) {
    const name = g.release ? (g.release.tag || g.release.title) : 'no release';
    const bits = [];
    for (const s of g.stages) {
      if (s.kind === 'level' || s.passed) continue;
      const n = s.entries.length;
      const lanes = `${n} lane${n === 1 ? '' : 's'}`;
      const status = s.stage.status;
      if (status === 'open') bits.push(`${s.kind === 'stage' ? `stage ${s.stage.ordinal}` : 'lane ∥'} open (${lanes})`);
      else bits.push(`${s.stage.title} (${lanes})`);
    }
    if (!g.release) {
      const n = g.count;
      parts.push(`${name} (${n})`);
    } else {
      // "v3.0.0 · stage 4 open (0 lanes) · lane ∥ open (6 lanes)", but "v4.0.0 Install Arc (1 lane)" for a release not yet open.
      const first = bits[0] ?? '';
      const glue = /^(stage \d+|lane ∥) open /.test(first) ? ' · ' : ' ';
      parts.push(bits.length ? `${name}${glue}${bits.join(' · ')}` : name);
    }
  }
  return parts.join(' · ');
}

// The fold line: "✓ 1 Runner Core · ✓ 2 … — passed, folded". null when nothing is folded.
export function foldedText(folded) {
  if (!folded?.length) return null;
  const names = folded.map((f) => `✓ ${f.ordinal != null ? `${f.ordinal} ` : ''}${f.title}`).join(' · ');
  return `${names} — passed, folded`;
}

export const foldedChanges = (folded) => (folded ?? []).reduce((n, f) => n + (f.landed ?? 0), 0);

// Rows in the drawn order, across groups (the keyboard walks this).
export function groupedIds(groups) {
  const ids = [];
  for (const g of groups ?? []) for (const s of g.stages) for (const e of s.entries) ids.push(e.row.sessionId);
  return ids;
}
