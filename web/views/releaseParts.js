// SPDX-License-Identifier: AGPL-3.0-or-later
// The pieces the release page
// (goalDetail.js) and the Stages page (goalStages.js) draw with. Not a routed view. The CSS is style.css's
// release & stage pages block.
//
// Everything here reads the release-shaped goal row GET /api/work/goals answers (web/mock/
// work_goals.json is its specification): gates (state green|red|ticked|unticked|unknown),
// stages with their own gates / review / plans / landed, stagePassed, reviews. A stage is a
// "lane" when its ordinal is null. Server data is agent-authored and untrusted: every
// string goes in through el()'s text nodes, nothing through innerHTML.

import { el, badge, fmtAgo, openModal, priorityChip } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { errorNotice } from '../ui/states.js';
import { ageChip } from '../ui/chips.js';
import { canOpenRelease, openRelease, canBackToPlanned, backToPlanned } from './releaseBuilderModel.js';

// The plan / task status badges are workShared.js's (TASK_STATUS_BADGE / PLAN_STATUS_BADGE). They are repeated here, six lines each, on
// purpose: workShared.js pulls in the markdown renderer (DOMPurify installs its hooks at import time and needs a DOM), and this module is
// imported by the board and cockpit views whose tests run without one — a change to a badge's tone is made in both places.
const TASK_BADGE = {
  pending: ['neutral', 'pending'], in_progress: ['info', 'in progress'], blocked: ['warning', 'blocked'], done: ['good', 'done'], cancelled: ['neutral', 'cancelled'], deferred: ['parked', 'deferred'],
};
const PLAN_BADGE = {
  draft: ['neutral', 'draft'], active: ['info', 'active'], done: ['good', 'done'], superseded: ['warning', 'superseded'], abandoned: ['serious', 'abandoned'],
};
const taskStatusBadge = (s) => badge(...(TASK_BADGE[s] ?? ['neutral', s]));
const planStatusBadge = (s) => badge(...(PLAN_BADGE[s] ?? ['neutral', s]));

// --- stages ----------------------------------------------------------------------------------------

export const isLane = (stage) => stage.ordinal == null;

// Ordered stages first (by ordinal), the lanes last (by the order the API gave them).
export function orderedStages(goal) {
  const all = goal.stages ?? [];
  return [
    ...all.filter((s) => !isLane(s)).sort((a, b) => a.ordinal - b.ordinal),
    ...all.filter(isLane),
  ];
}

// "stage 4" / "lane" — the word before the title.
export const stageKind = (stage) => (isLane(stage) ? 'lane' : `stage ${stage.ordinal}`);
export const stageNum = (stage) => (isLane(stage) ? '∥' : String(stage.ordinal));

// A stage title authored with HTML entities in it —
// "Renderer &amp; Provider Surfaces" — shows the entity literally, because el() puts every string in
// a TEXT node: the page looks double-escaped. The views escape nothing; the STORED text carries the
// entity (a stray "&amp;" in the authored title). plainText() decodes the entities an HTML
// escape step produces, ONE level, so "&amp;lt;" stays "&lt;". The single place: cleanGoals(goals)
// at the load seam (every view that fetches the release rows runs its rows through it, so every later
// use — labels, aria text, the edit draft — reads plain text) and stageTitle(stage) where a view is
// handed a stage that did not come through there (the Cockpit's tree).
const ENTITY = { '&amp;': '&', '&lt;': '<', '&gt;': '>', '&quot;': '"', '&#39;': "'", '&#x27;': "'" };
export const plainText = (text) => (text == null ? text : String(text).replace(/&(?:amp|lt|gt|quot|#39|#x27);/g, (m) => ENTITY[m]));
export const stageTitle = (stage) => plainText(stage?.title);
export function cleanGoals(goals) {
  return (goals ?? []).map((g) => (g?.stages?.some((s) => plainText(s.title) !== s.title)
    ? { ...g, stages: g.stages.map((s) => ({ ...s, title: plainText(s.title) })) }
    : g));
}

// The stage card's / ladder rung's visual state: passed | open | planned (the dashed "locked").
export const stageState = (stage) => (stage.status === 'passed' || stage.status === 'open' ? stage.status : 'planned');

// Whether a PLANNED stage may open, from the store's own rule
// (WorkStore.cpp check_stage_can_open, the PATCH {status:'open'} route): the release is current or frozen; a lane
// needs only that; an ordered stage also needs every lower-ordinal stage passed and no other ordered stage open.
// '' = it can open; otherwise the reason (the disabled button's tooltip). `short` is the same reason for the
// status badge ("release not open" / "opens after stage 2 passes"); the store has the last word and its refusal
// shows as the inline error.
export function stageOpenBlock(goal, stage) {
  if (stage.status === 'passed') return { reason: `${stageKind(stage)} already passed`, short: 'passed' };
  if (stage.status === 'open') return { reason: `${stageKind(stage)} is already open`, short: 'open' };
  if (goal.status !== 'current' && goal.status !== 'frozen') {
    return { reason: `release not open — a stage opens only inside an open release (the release is ${goal.status ?? 'unknown'}; set it current first)`, short: 'release not open' };
  }
  if (isLane(stage)) return { reason: '', short: '' };
  const others = (goal.stages ?? []).filter((s) => !isLane(s) && s.stage_id !== stage.stage_id);
  const lower = others.filter((s) => s.ordinal < stage.ordinal && s.status !== 'passed').sort((a, b) => a.ordinal - b.ordinal)[0];
  if (lower) {
    const short = `opens after stage ${lower.ordinal} passes`;
    return { reason: `${short} — a later stage opens only after every earlier one passed (stage ${lower.ordinal} is ${lower.status})`, short };
  }
  const open = others.find((s) => s.status === 'open');
  if (open) return { reason: `stage ${open.ordinal} is already open — one ordered stage at a time; pass it first (lanes may open beside it)`, short: `stage ${open.ordinal} is open` };
  return { reason: '', short: '' };
}

// The stage the header's primary button opens when nothing is open: the lowest unpassed ordered stage, else the
// first planned lane; null when there is none (every stage is open or passed).
export function nextStageToOpen(goal) {
  const stages = orderedStages(goal);
  return stages.find((s) => !isLane(s) && s.status !== 'passed' && s.status !== 'open') ?? stages.find((s) => isLane(s) && s.status !== 'passed' && s.status !== 'open') ?? null;
}

// YYYY-MM-DD / MM-DD out of an ISO stamp; '' for null.
export const isoDay = (iso) => (iso ? String(iso).slice(0, 10) : '');
export const isoMonthDay = (iso) => (iso ? String(iso).slice(5, 10) : '');

// --- gates -----------------------------------------------------------------------------------------

const CHECK_STATE = { green: 'ok', red: 'bad', ticked: 'tick', unticked: 'untick', unknown: 'wait' };
const GLYPH = { ok: '✓', run: '⟳', bad: '✗', wait: '○', tick: '☑', untick: '☐', rev: '•' };
export const gatePasses = (g) => g.state === 'green' || g.state === 'ticked';

// A gate's detail reads "<value> — <why>"; the value sits at the row's right, the why under the title.
export function splitDetail(detail) {
  const text = String(detail ?? '');
  const at = text.indexOf(' — ');
  return at < 0 ? { right: text, sub: '' } : { right: text.slice(0, at), sub: text.slice(at + 3) };
}

// The stage's review as a gate-like row (the PR/CL step: a human approves the stage).
export function reviewCheck(stage) {
  const r = stage.review ?? {};
  return {
    state: 'rev', kind: 'rev', glyphKey: 'rev',
    title: isLane(stage) ? 'Lane reviewed' : 'Stage reviewed',
    right: r.approved ? `${r.by ?? 'someone'} approved${r.at ? ` · ${isoMonthDay(r.at)}` : ''}` : 'not yet',
    approved: Boolean(r.approved),
  };
}

// Green count over the stage's gate rows PLUS its review row.
export function stageGateCounts(stage) {
  const gates = stage.gates ?? [];
  const green = gates.filter(gatePasses).length + (stage.review?.approved ? 1 : 0);
  return { green, total: gates.length + 1 };
}

// Why a stage cannot pass yet ('' when it can): the not-green rows, by title. Used as the
// disabled Pass button's title.
export function passBlockedReason(stage) {
  if (stage.status === 'passed') return `${stageKind(stage)} already passed`;
  if (stage.status !== 'open') return `${stageKind(stage)} is not open yet`;
  const reds = (stage.gates ?? []).filter((g) => !gatePasses(g)).map((g) => g.title);
  if (!stage.review?.approved) reds.push(isLane(stage) ? 'Lane reviewed' : 'Stage reviewed');
  if (!reds.length) return '';
  const { total } = stageGateCounts(stage);
  return `gate red: ${reds.length} of ${total} not green — ${reds.join('; ')}`;
}

// Whether the signed-in principal may write on this goal's workspace. /api/me carries no
// Maintainer role (only isAdmin and the per-workspace canWrite), so this is the best the
// client can see; the server (Maintainer on the write routes) is the real gate and its
// refusal is shown as such.
export function canWriteGoal(ctx, goal) {
  const me = ctx?.state?.me;
  if (!me) return true;
  if (me.isAdmin) return true;
  return Boolean(me.workspaces?.find((w) => w.slug === goal.workspace_id)?.canWrite);
}

// One computed / manual / review row of a gate box. `tick` (optional) = { can, onToggle(gate) }.
export function gateCheck(gate, tick = null) {
  const state = CHECK_STATE[gate.state] ?? 'wait';
  const manual = gate.kind === 'manual';
  const { right, sub } = splitDetail(gate.detail);
  let rightNode = right;
  if (manual) {
    const on = gate.state === 'ticked';
    const box = el('button', {
      class: `tickbox${on ? ' on' : ''}`, type: 'button', role: 'checkbox',
      'aria-checked': on ? 'true' : 'false',
      'aria-label': `${gate.title} — ${on ? 'ticked' : 'not ticked'}`,
      title: tick?.can ? (on ? 'Untick (Maintainer)' : 'Tick (Maintainer)') : 'Ticked by a Maintainer',
      disabled: !tick?.can,
      onclick: () => tick?.onToggle?.(gate),
    }, on ? '✓' : '');
    rightNode = box;
  } else if (gate.state === 'unknown') {
    rightNode = '—';
  }
  const note = manual ? [gate.note, gate.state === 'ticked' ? gate.tickedBy && `ticked by ${gate.tickedBy}` : ''].filter(Boolean).join(' · ') : sub;
  return {
    state, kind: manual ? 'man' : '', title: gate.title, right: rightNode, sub: manual ? note : sub,
    gateId: gate.gateId, gate,
  };
}

// The rows of a stage's gate box, in order: its gates, then the review step.
export function stageChecks(stage, tick = null) {
  return [...(stage.gates ?? []).map((g) => gateCheck(g, tick)), reviewCheck(stage)];
}

export function checkRow(c) {
  return el('div', { class: `check ${c.state}${c.kind ? ` ${c.kind}` : ''}`, 'data-gate': c.gateId ?? null },
    el('span', { class: 'g', 'aria-hidden': 'true' }, GLYPH[c.glyphKey ?? c.state] ?? '•'),
    el('span', { class: 'grow' }, c.title, c.sub ? el('span', { class: 's' }, c.sub) : null),
    el('span', { class: 'r' }, c.right));
}

// One square per gate row (plus the review as the round one), then "n/m".
export function gateStrip(stage) {
  const squares = (stage.gates ?? []).map((g) => {
    const s = CHECK_STATE[g.state] ?? 'wait';
    return el('i', { class: s === 'tick' ? 'man on' : s === 'untick' ? 'man' : s });
  });
  squares.push(el('i', { class: stage.review?.approved ? 'rev' : 'rev off' }));
  const { green, total } = stageGateCounts(stage);
  const rows = [...(stage.gates ?? []).map((g) => `${g.title}: ${g.state}`), `${reviewCheck(stage).title}: ${stage.review?.approved ? 'approved' : 'not yet'}`];
  return el('span', { class: 'gs', title: rows.join('\n'), role: 'img', 'aria-label': `gate ${green} of ${total} green` },
    squares, el('b', {}, `${green}/${total}`));
}

// --- members ---------------------------------------------------------------------------------------

// A plan's task split for a member row. `resolved` = done + cancelled + deferred (+ superseded, should
// task_counts ever carry it): a cancelled or deferred (parked on purpose) task is a settled
// outcome, not unfinished work. A plan
// marked done is complete whatever is left open on it (those tasks were deferred to a
// later release); an undone plan is complete once every task is resolved. Reads task_counts only
// (a plan without them counts as 0 tasks).
export function planCounts(p) {
  const c = p?.task_counts ?? {};
  const total = c.total ?? 0;
  const done = c.done ?? 0;
  const cancelled = c.cancelled ?? 0;
  const deferred = c.deferred ?? 0;
  const superseded = c.superseded ?? 0;
  const resolved = Math.min(total, done + cancelled + deferred + superseded);
  const open = Math.max(0, total - resolved);
  return { total, done, cancelled, deferred, superseded, resolved, open, complete: p.status === 'done' || (total > 0 && open === 0) };
}

export const planDone = (p) => planCounts(p).complete;

// The label of a plan row's counts. A complete plan reads like the plan page header:
// "N done · M cancelled · K deferred": K counts the tasks with the real `deferred` status plus, for the plans that
// predate it, the tasks still open on a plan marked done. A plan still in flight reads "done/total", with a muted
// "(M cancelled)" / "(K deferred)" when some were cancelled or parked.
// { text, muted } — muted is the trailing part the caller styles down ('' when none).
export function planCountsLabel(counts) {
  const { total, done, cancelled, open, complete } = counts;
  const deferred = counts.deferred ?? 0;
  if (complete) {
    const parts = [`${done} done`];
    if (cancelled > 0) parts.push(`${cancelled} cancelled`);
    if (open + deferred > 0) parts.push(`${open + deferred} deferred`);
    return { text: parts.join(' · '), muted: '' };
  }
  const muted = [cancelled > 0 ? `${cancelled} cancelled` : null, deferred > 0 ? `${deferred} deferred` : null].filter(Boolean).join(' · ');
  return { text: `${done}/${total}`, muted: muted ? ` (${muted})` : '' };
}

// THE cell of a count: the label first (a right-aligned text column of fixed width), the bar last (a
// fixed-width column), so down a list of rows every bar starts and ends at the same x whatever the
// label's length. One helper for the Stages page's member rows, the
// partial contributors and the Releases board's requirements line. CSS: style.css ".counts".
//   text/muted  the label ("5 done · 1 deferred"; muted = a trailing "(2 cancelled)")
//   pct, done   the fill's width (0-100) and whether the bar reads complete (green)
//   title       the bar's tooltip;  wide  the board's longer label column
export function countsCell({ text, muted = '', pct, done = false, title = '', wide = false }) {
  const fill = el('div', { class: 'meter-fill' });
  fill.style.width = `${Math.max(0, Math.min(100, pct))}%`;
  return el('span', { class: `r counts${wide ? ' wide' : ''}` },
    el('span', { class: 'cl', title: `${text}${muted}` }, text, muted ? el('span', { class: 'muted' }, muted) : null),
    el('span', { class: `meter${done ? ' done' : ''}`, title }, fill));
}

// The counts cell of a member row: full and green for a complete plan, else filled by resolved/total.
export function planMeter(counts) {
  const { total, resolved, complete } = counts;
  return countsCell({
    ...planCountsLabel(counts), pct: complete ? 100 : Math.round((100 * resolved) / Math.max(1, total)), done: complete,
    title: countsLine(counts),
  });
}

// The counts cell of a plain done/total pair (a partial contributor's staged subset).
export function meterOf(done, total) {
  return countsCell({ text: `${done}/${total}`, pct: Math.round((100 * done) / Math.max(1, total)), done: done >= total && total > 0, title: `${done} / ${total}` });
}

// The plans of a stage: the plan rows whose plan.stage_id is this stage (the full list, done ones
// too); when the plans feed does not carry them, the stage row's own open plans (ids + titles, no
// counts) stand in. { rows: [{ planId, title, done, total|null, finished }], omitted } — omitted is
// how many of the stage's plans (done ones) the feed gave no row for.
// One plans-feed row as a member row ({ planId, title, done, total, counts, finished }).
export function planMember(p) {
  const counts = planCounts(p);
  return { planId: p.plan_id, title: p.title, done: p.task_counts?.done ?? 0, total: p.task_counts?.total ?? 0, counts, finished: counts.complete };
}

export function stageMembers(stage, plans) {
  const joined = (plans ?? []).filter((p) => p.stage_id === stage.stage_id);
  if (joined.length) {
    return {
      rows: joined.map(planMember),
      omitted: Math.max(0, (stage.plans?.total ?? 0) - joined.length),
    };
  }
  const open = stage.plans?.open ?? [];
  return {
    rows: open.map((p) => ({ planId: p.planId, title: p.title, done: null, total: null, finished: false })),
    omitted: Math.max(0, (stage.plans?.total ?? 0) - open.length),
  };
}

// One member row: ✓/… mark, title (a link to the plan), the meter. `extra` nodes go under the title.
export function memberRow(m, extra = null) {
  return el('div', { class: 'member' },
    el('span', { class: `mk${m.finished ? ' done' : ''}`, 'aria-hidden': 'true' }, m.finished ? '✓' : '…'),
    el('span', { class: 't', title: m.title },
      m.planId ? el('a', { href: `#/work/plans/${encodeURIComponent(m.planId)}` }, m.title) : m.title,
      extra ? el('small', {}, extra) : null),
    m.total == null ? el('span', { class: 'r' }, m.finished ? 'done' : 'open') : m.counts ? planMeter(m.counts) : meterOf(m.done, m.total));
}

// --- chips and tiles --------------------------------------------------------------------------------

export const shortSha = (sha) => (sha ? String(sha).slice(0, 8) : '');

export function verChip(tag, lifecycle) {
  const cls = lifecycle === 'released' ? ' released' : lifecycle === 'planned' ? ' planned' : '';
  return el('span', { class: `chip ver${cls}`, title: 'the release tag' }, tag || 'untagged');
}

export function shaChip(sha) {
  return sha ? el('span', { class: 'chip sha', title: sha }, shortSha(sha)) : null;
}

const LIFE_BADGE = {
  planned: ['neutral', 'planned'], open: ['info', 'open'], frozen: ['warning', 'frozen'], released: ['good', 'released'],
};
export function lifecycleBadge(lifecycle, { gloss = false } = {}) {
  const [tone, label] = LIFE_BADGE[lifecycle] ?? ['neutral', lifecycle ?? '?'];
  // The board badge spells the stored word out: "open = current today".
  return badge(tone, gloss && lifecycle === 'open' ? `${label} = current today` : label);
}

// One hero tile: label, big number (or words), a note line. href makes it a link.
export function tile(label, value, note, { href = null, needs = false, tip = false } = {}) {
  return el(href ? 'a' : 'div', { class: `car${needs ? ' needs' : ''}${tip ? ' tip' : ''}`, href },
    el('div', { class: 'car-label' }, label),
    el('div', { class: 'tile-n' }, value),
    note ? el('div', { class: 'muted small' }, note) : null);
}

export const ago = (iso) => (iso ? fmtAgo(iso) : '');

// The lifecycle's index: planned 0, open 1, frozen 2, released 3.
export const LIFE_AT = { planned: 0, open: 1, frozen: 2, released: 3 };

// The release page and the Stages page share ONE row grammar: a plan is a compact row (chevron, mark, title, then the counts cell) that a click
// expands into an inset card (summary, status + priority chips, doing / next, Open plan / Descope…); loose
// tasks, partial contributors and dropped plans read like a gate check (glyph, title, priority chip, status
// badge) under a foldable section with an open / done / all filter. Expansion is a Set the page owns, so a
// redraw (every write redraws the page) keeps what the reader opened. Nothing here touches innerHTML.

// A <details> whose summary click is ours: it toggles the `open` attribute and the page's memo (a Set of keys),
// never the browser default, so the same code runs in the DOM stand-in. A click on a link / button inside the
// summary is that control's own and does not toggle.
export function wireFold(details, summary, memo, key) {
  summary.addEventListener('click', (ev) => {
    if (ev.target?.closest?.('a, button, input, select, textarea')) return;
    ev.preventDefault();
    const on = !details.hasAttribute('open');
    if (on) details.setAttribute('open', ''); else details.removeAttribute('open');
    if (memo) { if (on) memo.add(key); else memo.delete(key); }
  });
}

// What a plan is "doing" and what is "next", read off its tasks (the feeds carry no such field): the in-progress
// tasks, then the first pending one in ordinal order. { doing: [title], next: title|null }
export function planDoingNext(tasks) {
  const live = [...(tasks ?? [])].sort((a, b) => (a.ordinal ?? 0) - (b.ordinal ?? 0));
  return {
    doing: live.filter((t) => t.status === 'in_progress').map((t) => t.title),
    next: live.find((t) => t.status === 'pending')?.title ?? null,
  };
}

const countsLine = (c) => `${c.done} done · ${c.cancelled} cancelled${c.deferred > 0 ? ` · ${c.deferred} deferred` : ''} · ${c.open} open (${c.total} tasks)`;

// One plan row. `m` is a stageMembers() row ({ planId, title, done, total, counts, finished }); `plan` the plans-feed
// row (null when the feed gave none: the card then has only the link), `tasks` that plan's tasks (doing / next).
//   memo / key   the page's Set of expanded keys, and this row's key (default the plan id)
//   status       a badge node replacing the plan's own status (a partial contributor reads "partial")
//   where        the "stage 4 · Worktree Isolation" / "no stage" chip;  note  one more meta line
//   descope      null | { can, why, run({ slot, acts }) } — the Descope… button INSIDE the card; run() either opens a
//                modal or draws a form into `slot` (the card's own form slot, with `acts` the row to hide meanwhile)
export function planRow({ m, plan = null, tasks = [], memo = null, key = null, status = null, where = null, note = null, descope = null }) {
  const k = key ?? m.planId ?? m.title;
  const href = m.planId ? `#/work/plans/${encodeURIComponent(m.planId)}` : null;
  const summary = el('summary', {},
    el('span', { class: 'chev', 'aria-hidden': 'true' }, '▸'),
    el('span', { class: `mk${m.finished ? ' done' : ''}`, 'aria-hidden': 'true' }, m.finished ? '✓' : '…'),
    el('span', { class: 'tt', title: m.title }, href ? el('a', { href }, m.title) : m.title),
    m.total == null ? el('span', { class: 'r' }, m.finished ? 'done' : 'open') : m.counts ? planMeter(m.counts) : meterOf(m.done, m.total));

  const { doing, next } = planDoingNext(tasks);
  const meta = [];
  if (status) meta.push(status); else if (plan?.status) meta.push(planStatusBadge(plan.status));
  if (plan) meta.push(priorityChip(plan.importance));
  if (m.counts) meta.push(el('span', {}, countsLine(m.counts)));
  if (plan?.open_question_count) meta.push(el('span', { class: 'chip' }, `? ${plan.open_question_count} open question${plan.open_question_count === 1 ? '' : 's'}`));
  if (where) meta.push(el('span', { class: 'chip' }, where));
  // the ONE age chip: the same staleness tone the Work pages' plan cards carry
  const age = plan?.updated_at ? ageChip(plan.updated_at, null, { kind: 'plan', status: plan.status }) : null;
  if (age) meta.push(el('span', {}, 'updated ', age));
  if (note) meta.push(el('span', {}, note));

  const slot = el('div', { class: 'prow-slot' });
  const acts = el('div', { class: 'prow-acts' },
    href ? el('a', { class: 'btn btn-small', href }, 'Open plan →') : null,
    descope ? el('button', {
      class: 'btn btn-small', type: 'button', 'aria-label': `Descope ${m.title}`, disabled: !descope.can, title: descope.why ?? '',
      onclick: () => descope.run({ slot, acts }),
    }, 'Descope…') : null);

  const cardNode = el('div', { class: 'prow-card inset' },
    plan?.summary ? el('p', {}, linkifyText(plan.summary, { fileLink: viewerFileLink })) : null,
    meta.length ? el('div', { class: 'prow-meta' }, meta) : null,
    doing.length || next
      ? el('div', { class: 'prow-doing' },
          doing.length ? [el('b', {}, 'doing'), el('span', {}, doing.length > 1 ? `${doing[0]} (+${doing.length - 1} more)` : doing[0])] : null,
          next ? [el('b', {}, 'next'), el('span', {}, next)] : null)
      : null,
    acts, slot);

  const row = el('details', { class: `prow${m.finished ? ' finished' : ''}`, 'data-plan': m.planId ?? null, open: memo?.has(k) ? true : null }, summary, cardNode);
  wireFold(row, summary, memo, k);
  return row;
}

// A foldable section of rows ("Loose tasks", "Partial contributors", "Dropped from this release").
//   title / small   the bold name and its muted gloss;  right  the right cell (a counts cell or a word)
export function foldSection({ key, title, small = null, right = null, memo = null, open = false, children = [], cls = '' }) {
  const summary = el('summary', {},
    el('span', { class: 'chev', 'aria-hidden': 'true' }, '▸'),
    el('span', { class: 'tt' }, el('b', {}, title), small ? el('small', {}, small) : null),
    right ? (typeof right === 'string' ? el('span', { class: 'r' }, right) : right) : null);
  const body = el('div', { class: 'tbody' }, children);
  const section = el('details', { class: `tsec${cls ? ` ${cls}` : ''}`, 'data-section': key, open: (memo ? memo.has(key) : false) || open ? true : null }, summary, body);
  wireFold(section, summary, memo, key);
  return { section, body };
}

// --- loose tasks, partial contributors, dropped: the gate-check row grammar ---

// A task's glyph (the gate row's `.g`) and its class.
export const TASK_MARK = {
  pending: ['○', ''], in_progress: ['⟳', 'run'], blocked: ['✕', 'bad'], done: ['✓', 'ok'], cancelled: ['⊘', 'closed'], deferred: ['⏸', 'closed'], superseded: ['⊘', 'closed'],
};
export const taskIsOpen = (t) => t.status !== 'done' && t.status !== 'cancelled' && t.status !== 'deferred' && t.status !== 'superseded';

// The filter's three counts and its predicate. "done" is a done task (a cancelled one is a settled outcome but not
// a finished one: it shows under "all" only).
export function taskFilterCounts(tasks) {
  return { open: tasks.filter(taskIsOpen).length, done: tasks.filter((t) => t.status === 'done').length, all: tasks.length };
}
export function taskFilterRows(tasks, filter) {
  if (filter === 'done') return tasks.filter((t) => t.status === 'done');
  if (filter === 'all') return tasks;
  return tasks.filter(taskIsOpen);
}

export function taskRow(t) {
  const [glyph, cls] = TASK_MARK[t.status] ?? ['○', ''];
  return el('div', { class: `trow${taskIsOpen(t) ? '' : ' closed'}`, 'data-task': t.task_id ?? null },
    el('span', { class: `g ${cls}`, 'aria-hidden': 'true' }, glyph),
    el('span', { class: 'tt', title: t.title }, el('a', { href: '#/work/tasks' }, t.title), t.status === 'blocked' && t.close_note ? el('small', {}, linkifyText(t.close_note, { fileLink: viewerFileLink })) : null),
    el('span', { class: 'r' }, priorityChip(t.priority), taskStatusBadge(t.status)));
}

// A dropped plan: the same row, an arrow glyph, the recorded reason under the title, the date and who at the right.
export function droppedRow({ plan, entry }) {
  const who = entry.edited_by ?? entry.author_id ?? null;
  return el('div', { class: 'trow closed', 'data-plan': plan.plan_id },
    el('span', { class: 'g', 'aria-hidden': 'true' }, '↗'),
    el('span', { class: 'tt', title: plan.title },
      el('a', { href: `#/work/plans/${encodeURIComponent(plan.plan_id)}` }, plan.title),
      el('small', {}, linkifyText(entry.reason || '(no reason recorded)', { fileLink: viewerFileLink }))),
    el('span', { class: 'r', title: entry.edited_at ?? '' }, [entry.edited_at ? fmtAgo(entry.edited_at) : null, who].filter(Boolean).join(' · ')));
}

// open 6 | done 21 | all 27 — three toggles; the pressed one is the filter. onPick(name) redraws.
export function filterBar(counts, current, onPick) {
  return el('div', { class: 'tfilter', role: 'group', 'aria-label': 'Filter tasks' },
    ['open', 'done', 'all'].map((name) => el('button', {
      type: 'button', 'aria-pressed': name === current ? 'true' : 'false', 'data-filter': name, onclick: () => onPick(name),
    }, `${name} ${counts[name]}`)));
}

// --- landed changes: one bar per stage ---
export function landedRow(stage, max) {
  const n = stage.landed ?? 0;
  const fill = el('div', { class: 'meter-fill' });
  fill.style.width = `${max > 0 ? Math.round((100 * n) / max) : 0}%`;
  return el('div', { class: `lrow${isLane(stage) ? ' lane' : ''}`, 'data-stage': stage.stage_id },
    el('span', { class: 'n' }, stageNum(stage)),
    el('span', { class: 'tt', title: stage.title }, stage.title),
    el('span', { class: 'meter', title: `${n} changes landed` }, fill),
    el('span', { class: 'c' }, String(n)));
}

// --- writes ----------------------------------------------------------------------------------------

// A small modal that collects a note (a reopen / an unfreeze must say why) and runs onSubmit(note).
// The confirm button stays disabled until the note has text. A refusal from the server shows in
// the modal and leaves it open.
export function askNote({ title, label, confirm, onSubmit }) {
  const input = el('textarea', { rows: 3, 'aria-label': label, placeholder: label });
  const msg = el('div', {});
  const ok = el('button', { class: 'btn btn-primary', type: 'submit', disabled: true }, confirm);
  input.addEventListener('input', () => { ok.disabled = input.value.trim().length === 0; });
  let close = () => {};
  const cancel = el('button', { class: 'btn', type: 'button', onclick: () => close() }, 'Cancel');
  const formNode = el('form', { class: 'rel-form' }, input, msg, el('div', { class: 'form-row' }, ok, cancel));
  formNode.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    ok.disabled = true;
    try {
      await onSubmit(input.value.trim());
      close();
    } catch (e) {
      ok.disabled = false;
      msg.replaceChildren(errorNotice(e));
    }
  });
  close = openModal(title, formNode);
  return close;
}

// A yes/no modal for a destructive act (removing a manual check). The
// confirm button runs onConfirm(); a refusal shows in the modal and leaves it open.
export function askConfirm({ title, message, confirm, onConfirm }) {
  const msg = el('div', {});
  const ok = el('button', { class: 'btn btn-danger', type: 'submit' }, confirm);
  let close = () => {};
  const cancel = el('button', { class: 'btn', type: 'button', onclick: () => close() }, 'Cancel');
  const formNode = el('form', { class: 'rel-form' }, el('p', {}, message), msg, el('div', { class: 'form-row' }, ok, cancel));
  formNode.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    ok.disabled = true;
    try {
      await onConfirm();
      close();
    } catch (e) {
      ok.disabled = false;
      msg.replaceChildren(errorNotice(e));
    }
  });
  close = openModal(title, formNode);
  return close;
}

// --- the release lifecycle control -------------------------------------------------------------------------
// The ONE lifecycle control the release card of the builder and the release page (next to Freeze) share: a planned
// release offers "Open release" (planned → current, openRelease), an open one "Back to planned…"
// (backToPlanned; disabled with canBackToPlanned's reason while a stage is open; the caller asks first). Frozen and
// released show nothing here — Freeze / Unfreeze / Release stay where they are, and Open release never freezes or
// reaches. onOpen(write) / onBack(write) send the { method, path, body } they are handed; a refusal is the caller's
// to show inline under the control.
export function releaseLifecycleControl({ goal, canWrite, onOpen, onBack }) {
  const life = goal.lifecycle ?? (goal.status === 'current' ? 'open' : goal.status);
  if (life === 'planned') {
    const why = !canWrite ? 'Needs a Maintainer' : canOpenRelease(goal).reason;
    return el('button', {
      class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Open release', 'data-lifecycle': 'open', disabled: Boolean(why),
      title: why || 'planned → open: its stages may open; nothing is frozen or released (PATCH status current)',
      onclick: () => onOpen(openRelease(goal)),
    }, 'Open release');
  }
  if (life === 'open') {
    const why = !canWrite ? 'Needs a Maintainer' : canBackToPlanned(goal).reason;
    return el('button', {
      class: 'btn btn-small', type: 'button', 'aria-label': 'Back to planned…', 'data-lifecycle': 'planned', disabled: Boolean(why),
      title: why || 'open → planned (asks first) — only while no stage is open',
      onclick: () => onBack(backToPlanned(goal)),
    }, 'Back to planned…');
  }
  return null;
}
