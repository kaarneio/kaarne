// SPDX-License-Identifier: AGPL-3.0-or-later
// The Lanes mode of the Orchestrator board, as
// modules only: no mount, no CSS (the board mounts it and the stylesheet adds the rules for the class
// names listed at the bottom of this header). Lanes come in a fixed order (nothing here sorts by state);
// a lane IS a delegation tree: one direct child of the lead that has
// workers of its own, with every descendant of it.
//
// Imports neither orchestratorBoard.js nor ui/panels.js / ui/panelLayout.js (a test
// reads this file's imports to hold that line): the board hands in what it owns
// (renderJob, seen, onMessage, navigate) and the kit hands in the body.
//
//   deriveLanes(rows, workspaceSlug, { reportSeen? }) -> { leads, lanes }   pure
//     rows are ONE workspace section's rows, already lineage-collapsed
//     (sessionTree.js collapseLineages: a rotated lead is one row and every worker an
//     earlier iteration spawned hangs under the head). Every root that has children is
//     a lead (two leads = two lead lines). Its direct children that have children are
//     lanes; its direct children without children join the section's roots without
//     children in ONE last lane — "Direct & unattached" (a section with no lead at
//     all: "Unattached"). That last lane is always returned, even empty: joinLanes
//     needs somewhere to put what matches nothing.
//     Lane = { id, title, glyph, lead | null, workers, under, counts, origin, createdAt }.
//     id = lead.lineageId || lead.sessionId (a rotated Overseer keeps its lane and
//     its stored panel state), 'direct:' + workspaceSlug for the last lane. workers =
//     every descendant of the lane lead: the lead's own workers in sessionChildren.orderChildren
//     order, each followed by everything under it; under = { sessionId: parent row }
//     for those deeper ones (drawn one gutter in, "↳ under <parent>").
//     Lanes come back in their lead's createdAt order, the last lane last.
//
//   joinLanes(lanes, { jobs, attention, leads? }) -> lanes with `jobs` and `attention`
//     A job by sessionId, an attention item (boardAttention.deriveAttention's output)
//     by sessionId (a thread's is its originSessionId), a question by planId = the lane
//     lead's plan (origin.id for a plan origin, origin.planId for a task origin).
//     Whatever matches no lane goes to the last lane; a job or a thread (or any other
//     session item) whose session is not among the rows is labelled NOT_ON_PAGE.
//     `leads` (deriveLanes' leads) makes a Chief's own items "on this page" without a
//     lane of their own: they still land in the last lane, unlabelled.
//     lane.jobs = [{ job, who }] (who is '' or NOT_ON_PAGE), lane.attention = { needs, look }.
//
//   laneSummary(lane) -> a node (kit setSummary): one state dot per worker + countsText.
//   laneBadge(lane)   -> { tone: 'warning', count } | { tone: 'info', count } | null.
//
//   leadLine(lead, { lanes, sessions, seen?, getThreads?, onMessage?, navigate?, api? }) -> node
//     Message is boardMessage.js's messageAgent (the same helper as the Cockpit Peek):
//     the agent's open Inbox thread from getThreads() (the attention feed's, already fetched),
//     else a quick-message card; Open stays the transcript.
//   workerCard(row, { seen? }) / patchWorkerCard(node, row, { seen? })   the kit's stateCard
//     (ui/card.js): state = sessionState, title, chips = sessionBadges, line = the
//     open tool call, foot = the stats; patched in place by part with patchStateCard
//   lanePanelDef(lane, { renderJob, seen?, onOrigin? }) -> kit panel def (keepMounted); the lane's work
//     item is a link (originHref); onOrigin(workspaceSlug) runs on its click (the board points the
//     rest of the app at that workspace, as the List group title did).
//   patchLane(body, lane, { seen? })   in place: cards and job lines by key, so a node
//     lives as long as its session / job does.
//
// A worker card carries no Delete / Resume: it is one link to
// #/orchestrator/:id, and its badges are sessionBadges' (one rule, one module).
//
//   Lane refs: a lane whose
//   lead matches a lane REF (refs/heads/kaarne/lane-<name>, GET /api/lanes) gets ONE card in its body:
//   branch, tip (12), sweep state (none | sweeping · job <id> | attested <sha12> | ready to land <sha12>),
//   due and `stale` chips, and one meta line (ahead/behind main, tasks, age). Join = the lane ledger's
//   create line (owner=<session>, task=<id> | origin=<kind>:<id>) against the lead's lineage / origin, then
//   the merge lines' task=<id> against the lane's workers' origins. The pure half (normalizeLaneRefs,
//   matchLaneRef, laneRefView) and the DOM half (laneRefCard) are shared with the Overseer's session page
//   (orchestratorSession.js). A missing / empty / failing /api/lanes draws nothing and no error.
//   The queue position is NOT drawn (the Chief's CLEAR order lives in messages, no daemon row): the
//   derived "ready to land" is a full row on the tip AND merge-base == main HEAD.
//
// CSP: no style strings; every look is a class the stylesheet styles.
//
// Class names (the stylesheet adds the rules):
//   lead line  lane-lead, lane-lead-title, lane-lead-meta, lane-lead-spacer,
//              lane-lead-open, lane-lead-message, lane-lead-iteration (also on the lane lead row)
//   dots       lane-dot, lane-dot-needs-you | -working | -done | -failed, lane-dots,
//              lane-summary, lane-summary-text, lane-glyph
//   panel body lane-body, lane-origin, lane-lead-row (+ lane-lead-row-top/-meta/-age),
//              lane-section, lane-section-workers | -jobs | -attention, lane-heading,
//              lane-workers, lane-jobs, lane-job, lane-attention, lane-empty
//   worker card  the kit's card--state classes (ui/card.js; style.css),
//              data-depth="2" on a worker's worker
//   lane ref   lane-ref (+ data-state none|sweeping|attested|ready, data-stale), lane-ref-head, lane-ref-branch,
//              lane-ref-tip, lane-ref-sweep, lane-ref-job, lane-ref-due, lane-ref-stale, lane-ref-meta,
//              lane-ref-target (the gate line a job link scrolled to); the chevron is the kit's chev st-chev
//   lane body  .lane-body is the lane's one package and carries
//              data-state = its lead's state; the lead row is its first line, the work item next.

import { el, replace, reconcileChildren, fmtAgo } from '../dom.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { stateCard, patchStateCard } from '../ui/card.js';
import { buildSessionTree, sessionState } from './sessionTree.js';
import { stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { orderChildren, countChildren, countsText } from './sessionChildren.js';
import { sessionBadges, sessionBadgeGroups } from './sessionBadges.js';
import { attentionPanel } from './boardAttention.js';
import { NOT_ON_PAGE } from './boardGate.js';
import { messageAgent } from './boardMessage.js';
import { api as defaultApi } from '../api.js';

export { NOT_ON_PAGE };

const DIRECT_TITLE = 'Direct & unattached';
const UNATTACHED_TITLE = 'Unattached';
const DIRECT_GLYPH = '·';

const parentIdOf = (row) => row?.parentSessionId ?? row?.spawnedBySessionId ?? null;
const sessionHref = (id) => `#/orchestrator/${encodeURIComponent(id)}`;

// --- pure -----------------------------------------------------------------------

function flatten(entries, out = []) {
  for (const e of entries) {
    out.push(e.row);
    flatten(e.children, out);
  }
  return out;
}

// A lane's workers in one list, each of the lane lead's own workers
// (in orderChildren order) followed by everything under it (in orderChildren order too), so a
// worker's worker sits right under its parent. `under` maps such a deeper worker's sessionId to the
// row it hangs under (one gutter in, whatever the delegation depth: an inset never nests).
function laneWorkers(directs, reportSeen) {
  const byRow = new Map(directs.map((e) => [e.row, e]));
  const workers = [];
  const under = {};
  const walkUnder = (entries) => {
    for (const e of entries) for (const c of e.children) { under[c.row.sessionId] = e.row; walkUnder([c]); }
  };
  for (const row of orderChildren(directs.map((e) => e.row), reportSeen)) {
    const entry = byRow.get(row);
    workers.push(row);
    walkUnder([entry]);
    workers.push(...orderChildren(flatten(entry.children), reportSeen));
  }
  return { workers, under };
}

function stampOf(row) {
  const t = Date.parse(row?.createdAt ?? '');
  return Number.isNaN(t) ? Infinity : t;
}

function laneNames(lead) {
  // "Overseer P — …" is lane P; any other lead names its lane by its own title.
  const m = /^Overseer\s+([A-Za-z0-9])(?![A-Za-z0-9])/.exec(lead.title ?? '');
  if (m) return { title: `Lane ${m[1]}`, glyph: m[1] };
  const title = lead.title || lead.role || String(lead.sessionId).slice(0, 8);
  return { title, glyph: title.charAt(0).toUpperCase() };
}

function makeLane({ id, title, glyph, lead, workers, under = {}, origin, createdAt }) {
  return { id, title, glyph, lead, workers, under, counts: countChildren(workers), origin, createdAt };
}

export function deriveLanes(rows, workspaceSlug = '', { reportSeen = {} } = {}) {
  const tree = buildSessionTree(Array.isArray(rows) ? rows : []);
  const leads = [];
  const lanes = [];
  const loose = []; // direct workers of a lead + roots without children
  for (const root of tree) {
    if (root.children.length === 0) { loose.push(root.row); continue; }
    leads.push(root.row);
    for (const child of root.children) {
      if (child.children.length === 0) { loose.push(child.row); continue; }
      const lead = child.row;
      lanes.push(makeLane({
        id: lead.lineageId || lead.sessionId, ...laneNames(lead), lead,
        ...laneWorkers(child.children, reportSeen),
        origin: lead.origin ?? null, createdAt: lead.createdAt ?? null,
      }));
    }
  }
  // The lead's createdAt order — a stable sort, so equal or missing stamps keep arrival order.
  const ordered = lanes.map((lane, i) => ({ lane, i, t: stampOf(lane.lead) }))
    .sort((a, b) => (a.t === b.t ? a.i - b.i : a.t < b.t ? -1 : 1))
    .map((x) => x.lane);
  ordered.push(makeLane({
    id: `direct:${workspaceSlug}`, title: leads.length ? DIRECT_TITLE : UNATTACHED_TITLE, glyph: DIRECT_GLYPH,
    lead: null, workers: orderChildren(loose, reportSeen), origin: null, createdAt: null,
  }));
  return { leads, lanes: ordered };
}

function planOfLead(lane) {
  const o = lane.lead?.origin;
  if (!o) return null;
  return (o.kind === 'plan' ? o.id : o.planId) ?? null;
}

function memberIdsOf(row) {
  return row.lineage?.memberIds ?? [row.sessionId];
}

export function joinLanes(lanes, { jobs = [], attention = null, leads = [] } = {}) {
  const list = Array.isArray(lanes) ? lanes : [];
  const last = list.length - 1;
  const laneOfSession = new Map(); // sessionId (every iteration of a lineage) -> lane index
  const known = new Set(); // sessionIds that are among the rows
  list.forEach((lane, i) => {
    for (const row of [lane.lead, ...lane.workers]) {
      if (!row) continue;
      for (const id of memberIdsOf(row)) { laneOfSession.set(id, i); known.add(id); }
    }
  });
  for (const row of leads) for (const id of memberIdsOf(row)) known.add(id);
  const laneOfPlan = new Map();
  list.forEach((lane, i) => {
    const plan = planOfLead(lane);
    if (plan && !laneOfPlan.has(plan)) laneOfPlan.set(plan, i);
  });

  const out = list.map((lane) => ({ ...lane, jobs: [], attention: { needs: [], look: [] } }));
  if (last < 0) return out;

  for (const job of Array.isArray(jobs) ? jobs : []) {
    const onPage = Boolean(job?.sessionId) && known.has(job.sessionId);
    out[laneOfSession.get(job?.sessionId) ?? last].jobs.push({ job, who: onPage ? '' : NOT_ON_PAGE });
  }

  const place = (item, tier) => {
    let i;
    let shown = item;
    if (item.kind === 'question') {
      i = laneOfPlan.get(item.planId) ?? last;
    } else {
      i = laneOfSession.get(item.sessionId) ?? last;
      if (!item.sessionId || !known.has(item.sessionId)) {
        shown = { ...item, who: [item.who, NOT_ON_PAGE].filter(Boolean).join(' · ') };
      }
    }
    out[i].attention[tier].push(shown);
  };
  for (const item of attention?.needs ?? []) place(item, 'needs');
  for (const item of attention?.look ?? []) place(item, 'look');
  return out;
}

export function laneBadge(lane) {
  const needs = lane?.attention?.needs?.length ?? 0;
  if (needs > 0) return { tone: 'warning', count: needs };
  const flags = lane?.attention?.look?.length ?? 0;
  if (flags > 0) return { tone: 'info', count: flags };
  return null;
}

// --- DOM: small pieces ------------------------------------------------------------

function stateDot(state) {
  return el('span', { class: `lane-dot lane-dot-${state}`, title: stateWord(state), role: 'img', 'aria-label': stateWord(state) });
}

export function laneSummary(lane) {
  const workers = lane?.workers ?? [];
  return el('span', { class: 'lane-summary' },
    el('span', { class: 'lane-dots' }, ...workers.map((w) => stateDot(sessionState(w)))),
    el('span', { class: 'lane-summary-text' }, countsText(countChildren(workers)) || 'no workers'));
}

function badgeSig(nodes) {
  return nodes.map((n) => [n.className, n.getAttribute?.('title'), n.getAttribute?.('href'), n.textContent].join('\u0001')).join('\u0002');
}

function tokensText(row) {
  const n = Number(row?.usage?.contextTokens);
  return Number.isFinite(n) && n > 0 ? `context ${Math.round(n / 1000)}k tokens` : '';
}

function descendantCount(sessions, id) {
  const kids = new Map();
  for (const r of sessions) {
    const p = parentIdOf(r);
    if (!p) continue;
    if (!kids.has(p)) kids.set(p, []);
    kids.get(p).push(r.sessionId);
  }
  const seen = new Set([id]);
  const queue = [id];
  while (queue.length) {
    for (const c of kids.get(queue.shift()) ?? []) {
      if (seen.has(c)) continue;
      seen.add(c);
      queue.push(c);
    }
  }
  return seen.size - 1;
}

function defaultNavigate(href) { navigateHash(href); }

// One line per lead: state dot, title, the row's badges, "context 122k tokens · 3 lanes ·
// 14 sessions under it", Open, Message. The lineage chip is drawn here as a plain label
// (the board's own chip, with its expandable chain, stays in orchestratorBoard.js).
export function leadLine(lead, { lanes = [], sessions = [], seen = {}, getThreads = () => [], onMessage = null, navigate = defaultNavigate, api } = {}) {
  const iteration = lead.lineage?.iteration ?? lead.rotationIteration;
  const laneCount = lanes.filter((l) => l.lead && parentIdOf(l.lead) === lead.sessionId).length;
  const under = descendantCount(sessions, lead.sessionId);
  const meta = [
    tokensText(lead),
    `${laneCount} ${laneCount === 1 ? 'lane' : 'lanes'}`,
    `${under} ${under === 1 ? 'session' : 'sessions'} under it`,
  ].filter(Boolean).join(' · ');
  const state = sessionState(lead);
  return el('div', { class: 'lane-lead surf', 'data-session-id': lead.sessionId, 'data-state': state },
    stateDot(state),
    el('strong', { class: 'lane-lead-title' }, lead.title || lead.sessionId),
    iteration > 1 ? el('span', { class: 'badge badge-neutral lane-lead-iteration', title: 'Context rotations' }, `iteration ${iteration}`) : null,
    ...sessionBadges(lead, seen),
    el('span', { class: 'lane-lead-meta muted small' }, meta),
    el('span', { class: 'lane-lead-spacer' }),
    el('a', { class: 'btn btn-small lane-lead-open', href: sessionHref(lead.sessionId), title: 'Open the session page — its transcript' }, 'Open'),
    el('button', {
      class: 'btn btn-small lane-lead-message', type: 'button',
      onclick: () => (onMessage ?? ((id) => messageAgent(id, {
        ids: memberIdsOf(lead), title: lead.title || id, getThreads, navigate, ...(api ? { api } : {}),
      })))(lead.sessionId),
    }, 'Message'));
}

// --- DOM: session cards (worker cards and the lead's own row) -----------------------

const cardState = new WeakMap(); // node -> { slots, sigs }

function paint(node, name, sig, build) {
  const st = cardState.get(node);
  if (!st || st.sigs[name] === sig) return;
  st.sigs[name] = sig;
  replace(st.slots[name], build());
}

function openToolText(row) {
  const c = row.lastToolCall;
  if (row.status !== 'running' || !c || c.endedAt) return null;
  return { text: c.inputPreview || c.name || '', title: c.inputPreview ? `${c.name}: ${c.inputPreview}` : (c.name ?? '') };
}

function statsText(row) {
  return `${row.turnCount ?? 0} turns · ${row.toolCallCount ?? 0} calls · ${row.filesTouched ?? 0} files · ${fmtAgo(row.updatedAt)}`;
}

function makeCard(row, cls, slotNames) {
  const slots = Object.fromEntries(slotNames.map((n) => [n, el('div', { class: `${cls}-${n}` })]));
  const node = el('a', { class: cls, href: sessionHref(row.sessionId), 'data-session-id': row.sessionId, title: 'Open this session' }, ...Object.values(slots));
  cardState.set(node, { slots, sigs: {} });
  return node;
}

// The rotation count of a lineage head (1 = never rotated): the lineage chain's when the row was
// collapsed, else the row's own.
function iterationOf(row) {
  return row?.lineage?.iteration ?? row?.rotationIteration ?? 1;
}

// "iteration N" on a lane lead row, between its role and its status chips (as the
// Chief's lead line and the tree carry it). Nothing for a lead that never rotated.
function iterationChip(row) {
  const n = iterationOf(row);
  return n > 1 ? el('span', { class: 'badge badge-neutral lane-lead-iteration', title: 'Context rotations' }, `iteration ${n}`) : null;
}

function paintCommon(node, row, seen, cls) {
  const state = sessionState(row);
  node.className = `${cls} ${cls}-${state} surf`; // .surf = a child card of the lane's package
  node.setAttribute('data-state', state);
  node.setAttribute('href', sessionHref(row.sessionId));
  paint(node, 'top', `${state}|${row.title}`, () => [stateDot(state), el('span', { class: `${cls}-title` }, row.title || row.sessionId)]);
  const g = sessionBadgeGroups(row, seen);
  const badges = [...g.lead, ...g.title, iterationChip(row), ...g.status].filter(Boolean);
  paint(node, 'meta', badgeSig(badges), () => badges);
}

const LEADROW = 'lane-lead-row';

// The worker card is the kit's stateCard; patchStateCard rewrites only the parts whose
// signature changed (the chips by badgeSig, as the old meta slot did), so a poll that
// changes nothing replaces no node.
// A worker's own worker (`under` = the row it hangs under) is the same inset one
// gutter in (data-depth="2"); its line names the parent ("↳ under <parent title>") instead of
// the open tool call, which its status chip still carries.
function underLine(parent) {
  const name = parent.title || parent.sessionId;
  return el('span', { title: `spawned by ${name} (${parent.sessionId})` }, `↳ under ${name}`);
}

function workerCardOpts(row, seen, under) {
  const tool = openToolText(row);
  const chips = sessionBadges(row, seen);
  return {
    state: sessionState(row),
    title: row.title || row.sessionId,
    chips,
    chipsSig: badgeSig(chips),
    line: under ? underLine(under) : tool && tool.text ? el('span', { title: tool.title }, tool.text) : null,
    foot: statsText(row),
    href: sessionHref(row.sessionId),
  };
}

function markDepth(node, under) {
  if (under) node.setAttribute('data-depth', '2');
  else node.removeAttribute('data-depth');
}

export function workerCard(row, { seen = {}, under = null } = {}) {
  const node = stateCard(workerCardOpts(row, seen, under));
  node.setAttribute('data-session-id', row.sessionId);
  node.setAttribute('title', 'Open this session');
  markDepth(node, under);
  return node;
}

export function patchWorkerCard(node, row, { seen = {}, under = null } = {}) {
  patchStateCard(node, workerCardOpts(row, seen, under));
  markDepth(node, under);
}

function leadRow(row, seen) {
  const node = makeCard(row, LEADROW, ['top', 'meta', 'age']);
  patchLeadRow(node, row, seen);
  return node;
}

function patchLeadRow(node, row, seen) {
  paintCommon(node, row, seen, LEADROW);
  const age = fmtAgo(row.updatedAt);
  paint(node, 'age', age, () => el('span', { class: 'muted small' }, age));
}

// --- lane refs ----------------------------------------------------------

export const LANE_STALE_HOURS = 24; // no lane_merge in 24 h and no running sweep
export const LANE_REFS_TTL_MS = 30000;
const SHA12 = 12;

const sha12 = (s) => String(s ?? '').slice(0, SHA12);

// GET /api/lanes -> { lanes: [lane_status_json], total, primaryTip }. Anything else (a 404 body, null,
// a string, a lane without a name or tip) is "no lanes": the board shows no lane column, no error.
export function normalizeLaneRefs(resp) {
  const list = Array.isArray(resp?.lanes) ? resp.lanes : [];
  const lanes = list.filter((l) => l && typeof l === 'object' && typeof l.lane === 'string' && l.lane && typeof l.tip === 'string' && l.tip);
  const top = typeof resp?.primaryTip === 'string' && resp.primaryTip ? resp.primaryTip : null;
  return { lanes, primaryTip: top };
}

// A ledger line's id fields: `origin=plan:<id>` / `origin=task:<id>` give <id>; `task=<id>` is the id; "-" and
// "operator" name nothing.
function ledgerIds(entry) {
  const f = entry?.fields ?? {};
  const out = { owner: [], origin: [] };
  const owner = f.owner ?? f.session;
  if (owner && owner !== '-' && owner !== 'operator') out.owner.push(owner);
  for (const raw of [f.task, f.origin]) {
    if (!raw || raw === '-' || raw === 'operator') continue;
    out.origin.push(raw.includes(':') ? raw.slice(raw.indexOf(':') + 1) : raw);
  }
  return out;
}

function leadKeys(lead) {
  const sessions = new Set();
  const origins = new Set();
  for (const id of memberIdsOf(lead)) sessions.add(id);
  if (lead.lineageId) sessions.add(lead.lineageId);
  if (lead.origin?.id) origins.add(lead.origin.id);
  if (lead.origin?.planId) origins.add(lead.origin.planId);
  return { sessions, origins };
}

// The ref whose ledger names this board lane, or null. `lane` = { lead, workers } (a board lane, or a lead
// row alone on the session page). Strength: the create line's owner is the lead's session / lineage (4); its
// origin is the lead's own plan/task (3); a merge line's task= is the origin of one of the lane's workers (1,
// at most once per task). The best score wins, the first ref by name on a tie; 0 = no match.
export function matchLaneRef(lane, refs) {
  const lead = lane?.lead ?? null;
  if (!lead) return null;
  const { sessions, origins } = leadKeys(lead);
  const workerTasks = new Set();
  for (const w of lane.workers ?? []) {
    if (w?.origin?.id) workerTasks.add(w.origin.id);
  }
  let best = null;
  let bestScore = 0;
  for (const ref of [...(refs?.lanes ?? [])].sort((a, b) => String(a.lane).localeCompare(String(b.lane)))) {
    let score = 0;
    const ledger = Array.isArray(ref.ledger) ? ref.ledger : [];
    const create = ledger.find((e) => e?.verb === 'lane_create');
    if (create) {
      const ids = ledgerIds(create);
      if (ids.owner.some((id) => sessions.has(id))) score += 4;
      if (ids.origin.some((id) => origins.has(id))) score += 3;
    }
    const tasks = new Set();
    for (const e of ledger) {
      if (e?.verb !== 'lane_merge') continue;
      for (const id of ledgerIds(e).origin) if (workerTasks.has(id)) tasks.add(id);
    }
    score += tasks.size;
    if (score > bestScore) { best = ref; bestScore = score; }
  }
  return best;
}

const unixOf = (e) => (Number.isFinite(Number(e?.atUnix)) ? Number(e.atUnix) : null);

function ageWords(hours) {
  const h = Number(hours);
  if (!Number.isFinite(h) || h < 0) return '';
  if (h < 1) return '< 1 h';
  if (h < 48) return `${Math.floor(h)} h`;
  return `${Math.floor(h / 24)} d`;
}

// One lane ref -> everything its card prints, as plain data (the card is rewritten only when this changes).
// `primaryTip` = main's HEAD (the response's top-level one when the lane row has none). `nowUnix` is injectable.
export function laneRefView(ref, { primaryTip = null, nowUnix = Date.now() / 1000 } = {}) {
  const tip = String(ref.tip);
  const main = ref.primaryTip || primaryTip || null;
  const ahead = Number(ref.ahead) || 0;
  const behind = Number(ref.behind) || 0;
  const landed = ref.landed === true || ahead === 0;
  const ledger = Array.isArray(ref.ledger) ? ref.ledger : [];
  const due = ref.due ?? {};
  const merges = Number.isFinite(Number(due.merges)) ? Number(due.merges) : ledger.filter((e) => e?.verb === 'lane_merge').length;

  const job = ref.sweepJob && ref.sweepJob.jobId ? ref.sweepJob : null;
  const full = (Array.isArray(ref.fullAttestations) ? ref.fullAttestations : []).filter((r) => r && (!r.commit || r.commit === tip));
  const based = Boolean(ref.mergeBase) && (main ? ref.mergeBase === main : true) && behind === 0;
  let sweep;
  if (job) {
    const queued = job.status === 'queued';
    const lead = queued ? 'sweep queued · ' : 'sweeping · ';
    sweep = { state: 'sweeping', text: `${lead}job ${job.jobId}`, jobId: job.jobId, lead };
  } else if (full.length && !landed && based) {
    sweep = { state: 'ready', text: `ready to land ${sha12(tip)}`, jobId: null, lead: '' };
  } else if (full.length && !landed) {
    sweep = { state: 'attested', text: `attested ${sha12(tip)}${behind > 0 ? ` · behind main ${behind}` : ''}`, jobId: null, lead: '' };
  } else {
    sweep = { state: 'none', text: 'no sweep', jobId: null, lead: '' };
  }

  // stale: no lane_merge in 24 h (a lane with none counts from its creation) and no sweep in flight.
  const merged = ledger.filter((e) => e?.verb === 'lane_merge').map(unixOf).filter((t) => t != null);
  const created = ledger.find((e) => e?.verb === 'lane_create') ?? ledger[0] ?? null;
  const createdAt = created ? unixOf(created) : null;
  const lastActive = merged.length ? Math.max(...merged) : createdAt;
  const quietHours = lastActive != null ? (nowUnix - lastActive) / 3600 : null;
  const stale = !job && !landed && quietHours != null && quietHours >= LANE_STALE_HOURS;

  const taskCap = Number(due.taskCap) || 5;
  const dueChips = [];
  if (due.tasks) dueChips.push({ key: 'tasks', text: `due · ${merges} of ${taskCap} tasks` });
  if (due.age) dueChips.push({ key: 'age', text: `due · ${due.ageCapHours ?? 24} h` });
  const age = ageWords(due.ageHours ?? (createdAt != null ? (nowUnix - createdAt) / 3600 : null));
  const meta = [
    `${ahead} ahead · ${behind} behind main`,
    `${merges} ${merges === 1 ? 'task' : 'tasks'} merged`,
    age ? `age ${age}` : '',
    stale ? `quiet ${ageWords(quietHours)}` : '',
  ].filter(Boolean).join(' · ');
  const name = `${ref.lane} — ${sweep.text}${stale ? ' — stale' : ''}${dueChips.length ? ` — ${dueChips.map((d) => d.text).join(', ')}` : ''}`;
  return { branch: ref.lane, tip, tip12: sha12(tip), ahead, behind, landed, tasks: merges, age, sweep, stale, due: dueChips, meta, name };
}

const collapsedRefs = new Set(); // branches whose card the user collapsed (kept across repaints)

function revealGateJob(jobId, ev) {
  const doc = globalThis.document;
  const gate = doc?.querySelector?.('[data-panel-id="gate"]');
  if (!gate) return; // no gate panel on this page: the link navigates to the board
  ev.preventDefault?.();
  const id = String(jobId).replace(/[^\w-]/g, '');
  const line = gate.querySelector?.(`[data-rkey="${id}"]`) ?? gate;
  line.scrollIntoView?.({ block: 'nearest' });
  line.classList?.add('lane-ref-target');
  setTimeout(() => line.classList?.remove('lane-ref-target'), 2500);
}

// The card: a header row (chevron BUTTON, branch, tip, sweep state, due and stale chips) and, open, one meta
// line. Collapsed = the header row alone (the chevron rule of the role cards).
export function laneRefCard(view, { onJob = revealGateJob } = {}) {
  const open = !collapsedRefs.has(view.branch);
  const chev = el('button', {
    class: 'chev st-chev', type: 'button', 'aria-expanded': open ? 'true' : 'false', 'aria-label': `${open ? 'Collapse' : 'Expand'} ${view.branch}`,
  }, '▸');
  const sweep = el('span', { class: `chip lane-ref-sweep lane-ref-sweep-${view.sweep.state}`, 'data-sweep': view.sweep.state },
    view.sweep.jobId
      ? [view.sweep.lead, el('a', {
        class: 'lane-ref-job', href: '#/orchestrator', 'data-job-id': view.sweep.jobId, title: 'Show this job in the Gate & build jobs panel',
        onclick: (ev) => onJob(view.sweep.jobId, ev),
      }, `job ${view.sweep.jobId}`)]
      : view.sweep.text);
  const head = el('div', { class: 'lane-ref-head' },
    chev,
    el('strong', { class: 'lane-ref-branch mono' }, view.branch),
    el('span', { class: 'lane-ref-tip mono', title: `lane tip ${view.tip}` }, view.tip12),
    sweep,
    ...view.due.map((d) => el('span', { class: `chip lane-ref-due lane-ref-due-${d.key}`, title: 'The lane is due for its sweep (5 tasks or 24 h)' }, d.text)),
    view.stale ? el('span', { class: 'chip lane-ref-stale', title: 'No lane_merge in 24 h and no sweep running (design §5)' }, 'stale') : null);
  const meta = el('p', { class: 'lane-ref-meta muted small' }, view.meta);
  meta.hidden = !open;
  const node = el('section', {
    class: 'lane-ref surf', role: 'group', 'aria-label': view.name,
    'data-state': view.sweep.state, 'data-stale': view.stale ? 'true' : 'false', 'data-branch': view.branch,
  }, head, meta);
  chev.addEventListener('click', () => {
    const closing = !collapsedRefs.has(view.branch);
    if (closing) collapsedRefs.add(view.branch); else collapsedRefs.delete(view.branch);
    chev.setAttribute('aria-expanded', closing ? 'false' : 'true');
    chev.setAttribute('aria-label', `${closing ? 'Expand' : 'Collapse'} ${view.branch}`);
    meta.hidden = closing;
  });
  return node;
}

// The page's one lane-refs feed: a cached GET /api/lanes (every lane's panel shares it). Never rejects: a 404, a
// failure or a malformed body is the last good answer, else empty (and is retried after the TTL).
const laneFeed = { data: { lanes: [], primaryTip: null }, at: 0, inflight: null };

export function resetLaneRefs() {
  laneFeed.data = { lanes: [], primaryTip: null };
  laneFeed.at = 0;
  laneFeed.inflight = null;
  collapsedRefs.clear();
}

export function laneRefsSnapshot() {
  return laneFeed.data;
}

export function loadLaneRefs({ api = defaultApi, force = false, ttlMs = LANE_REFS_TTL_MS } = {}) {
  if (laneFeed.inflight) return laneFeed.inflight;
  if (!force && laneFeed.at && Date.now() - laneFeed.at < ttlMs) return Promise.resolve(laneFeed.data);
  const p = (async () => {
    try {
      laneFeed.data = normalizeLaneRefs(await api.get('/api/lanes', { fresh: true }));
    } catch {
      // 404 (an older daemon), 5xx, offline: keep the last good answer; with none, no lane column and no error state
    }
    laneFeed.at = Date.now();
    return laneFeed.data;
  })().finally(() => { laneFeed.inflight = null; });
  laneFeed.inflight = p;
  return p;
}

// What a lane's (or the session page's) card draws from `refs`: a node, or null.
export function laneRefNodeFor(lane, refs = laneFeed.data, opts = {}) {
  const ref = matchLaneRef(lane, refs);
  if (!ref) return null;
  const view = laneRefView(ref, { primaryTip: refs.primaryTip, ...(opts.nowUnix != null ? { nowUnix: opts.nowUnix } : {}) });
  return laneRefCard(view, opts.onJob ? { onJob: opts.onJob } : {});
}

// --- DOM: the lane panel -------------------------------------------------------------

const bodyState = new WeakMap(); // body -> { refs, renderJob, seen, onOrigin, sigs }

// Where a lane's work item (its lead's origin) is opened: the same rule the board's List
// group title used (the routing search.js's workHitHref set). A task
// or question with an owning plan links into that plan (origin.planId), one with none falls
// back to its flat list rather than a dead link. null for no origin / an unknown kind.
export function originHref(origin) {
  if (!origin) return null;
  if (origin.kind === 'plan') return `#/work/plans/${encodeURIComponent(origin.id)}`;
  if (origin.kind === 'task') return origin.planId ? `#/work/plans/${encodeURIComponent(origin.planId)}` : '#/work/tasks';
  if (origin.kind === 'question') return origin.planId ? `#/work/plans/${encodeURIComponent(origin.planId)}` : '#/work/questions';
  return null;
}

// Each row prints "<n> min ago": the minute bucket keeps those texts fresh.
const attentionSig = (a) => JSON.stringify([Math.floor(Date.now() / 60000), ...[a?.needs ?? [], a?.look ?? []].map((tier) => tier.map((i) => [i.kind, i.title, i.who, i.at, i.href]))]);

function buildBody(body, renderJob, seen, onOrigin) {
  const refs = {
    origin: el('p', { class: 'lane-origin muted small' }),
    leadHost: el('div', { class: 'lane-lead-host' }),
    laneRef: el('div', { class: 'lane-ref-host' }),
    workersHead: el('h3', { class: 'lane-heading' }),
    workers: el('div', { class: 'lane-workers' }),
    workersEmpty: el('p', { class: 'lane-empty muted small' }, 'No sessions here yet.'),
    jobs: el('div', { class: 'lane-jobs' }),
    attention: el('div', { class: 'lane-attention' }),
  };
  refs.workersSection = el('section', { class: 'lane-section lane-section-workers' }, refs.workersHead, refs.workersEmpty, refs.workers);
  refs.jobsSection = el('section', { class: 'lane-section lane-section-jobs surf' }, el('h3', { class: 'lane-heading' }, 'Build & gate'), refs.jobs);
  // No heading of its own — the attention tiers (WAITING FOR YOU / WORTH A LOOK) are its labels.
  refs.attentionSection = el('section', { class: 'lane-section lane-section-attention surf', 'aria-label': 'Messages, questions, flags' }, refs.attention);
  // The lane body is the lane's ONE package: the lead row is its
  // header line, the work item its meta line under it, then the workers (insets), the jobs and the
  // attention rows. data-state on it = the lead's state (the package's bar); none for a lane with no lead.
  // The .surf hooks for the card system — the lane body is the
  // PACKAGE (transparent: it holds cards), the lead row, the Build & gate section and the attention section are
  // its CHILD cards (rows never sit naked in a transparent package), the worker cards (card--state) too.
  refs.body = el('div', { class: 'lane-body surf' }, refs.leadHost, refs.origin, refs.laneRef, refs.workersSection, refs.jobsSection, refs.attentionSection);
  replace(body, refs.body);
  refs.laneRef.hidden = true;
  bodyState.set(body, { refs, renderJob, seen, onOrigin, sigs: {}, lane: null });
}

// The lane's ref card, in place: drawn only when /api/lanes names a ref for this lane; rewritten only when what
// it prints changed (the minute bucket keeps "age" and "stale" fresh); the feed refreshes at most every 30 s.
function paintLaneRef(body, lane) {
  const st = bodyState.get(body);
  if (!st) return;
  st.lane = lane;
  const feed = laneRefsSnapshot();
  const ref = matchLaneRef(lane, feed);
  const view = ref ? laneRefView(ref, { primaryTip: feed.primaryTip }) : null;
  const sig = view ? JSON.stringify([view, Math.floor(Date.now() / 60000)]) : '';
  if (st.sigs.laneRef === sig) return;
  st.sigs.laneRef = sig;
  st.refs.laneRef.hidden = !view;
  replace(st.refs.laneRef, view ? laneRefCard(view) : null);
}

function refreshLaneRef(body) {
  loadLaneRefs().then(() => {
    const st = bodyState.get(body);
    if (st?.lane) paintLaneRef(body, st.lane);
  });
}

export function patchLane(body, lane, { seen } = {}) {
  const st = bodyState.get(body);
  if (!st) return;
  if (seen) st.seen = seen;
  const { refs } = st;
  const workers = lane.workers ?? [];

  const originRow = lane.lead?.origin ?? null;
  const origin = originRow ? (originRow.title || originRow.id || '') : '';
  const href = originHref(originRow);
  refs.origin.hidden = !origin;
  const originSig = `${origin}|${href ?? ''}`;
  if (st.sigs.origin !== originSig) {
    st.sigs.origin = originSig;
    replace(refs.origin, href
      ? el('a', {
          href, title: "Open this plan/task/question — switches your workspace context to match this session's.",
          onclick: () => st.onOrigin?.(lane.lead?.workspaceSlug ?? null),
        }, origin)
      : origin);
  }

  const lead = lane.lead;
  refs.leadHost.hidden = !lead;
  if (lead) refs.body.setAttribute('data-state', sessionState(lead));
  else refs.body.removeAttribute('data-state');
  if (lead) {
    let node = refs.leadHost.firstChild;
    if (node && node.getAttribute('data-session-id') !== lead.sessionId) { replace(refs.leadHost); node = null; }
    if (node) patchLeadRow(node, lead, st.seen);
    else refs.leadHost.append(leadRow(lead, st.seen));
  } else replace(refs.leadHost);

  const heading = `Workers (${workers.length})`;
  if (st.sigs.heading !== heading) { st.sigs.heading = heading; replace(refs.workersHead, heading); }
  refs.workersEmpty.hidden = workers.length > 0;
  const under = lane.under ?? {};
  reconcileChildren(refs.workers, workers, (w) => w.sessionId, {
    create: (w) => workerCard(w, { seen: st.seen, under: under[w.sessionId] ?? null }),
    update: (node, w) => patchWorkerCard(node, w, { seen: st.seen, under: under[w.sessionId] ?? null }),
  });

  const jobs = lane.jobs ?? [];
  refs.jobsSection.hidden = jobs.length === 0;
  const paintJob = (node, e) => {
    // A running or queued job prints an elapsed time: re-draw it every 15 s even when the poll changed nothing.
    const live = e.job.status === 'running' || e.job.status === 'queued';
    const sig = JSON.stringify([e.job, e.who, live ? Math.floor(Date.now() / 15000) : 0]);
    if (node._sig === sig) return;
    node._sig = sig;
    replace(node, st.renderJob(e.job, { who: e.who }));
  };
  reconcileChildren(refs.jobs, jobs, (e) => e.job.jobId, {
    create: (e) => { const node = el('div', { class: 'lane-job' }); paintJob(node, e); return node; },
    update: paintJob,
  });

  paintLaneRef(body, lane);
  refreshLaneRef(body);

  const items = (lane.attention?.needs?.length ?? 0) + (lane.attention?.look?.length ?? 0);
  refs.attentionSection.hidden = items === 0;
  const sig = attentionSig(lane.attention);
  if (st.sigs.attention !== sig) {
    st.sigs.attention = sig;
    replace(refs.attention, items ? attentionPanel({ result: lane.attention }) : null);
  }
}

// -> a kit panel def. keepMounted: the body mounts once and lives on through collapse and
// hide, so the board keeps calling patchLane(body, lane) on the SAME body every poll; the
// summary and badge are the host's setSummary(id, laneSummary(lane)) / setBadge(id, laneBadge(lane)).
export function lanePanelDef(lane, { renderJob, seen = {}, onOrigin } = {}) {
  if (typeof renderJob !== 'function') throw new TypeError('lanePanelDef needs renderJob(job, { who })');
  return {
    id: lane.id,
    title: lane.title,
    glyph: lane.glyph,
    icon: el('span', { class: 'lane-glyph', 'aria-hidden': 'true' }, lane.glyph),
    keepMounted: true,
    mount(body) {
      buildBody(body, renderJob, seen, onOrigin);
      patchLane(body, lane);
    },
  };
}
