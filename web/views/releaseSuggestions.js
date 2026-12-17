// SPDX-License-Identifier: AGPL-3.0-or-later
// The AI rail's cards, as data.
//
// PURE: no DOM, no fetch, no clock. Two sources of cards, one shape:
//   * checkCards(goal, plans, tasks)   the deterministic checks (releaseBuilderModel.checks) — no model call;
//   * parseSuggestions(answer, ctx)    the model's ONE fenced ```kaarne-suggestions block (askAiTemplates.releaseBuilderPrompt
//                                      asks for it) -> order / unbound / gates / note cards. Never throws: a block that
//                                      cannot be read is one 'could not read the suggestion' card.
//
// Scope: SUGGEST-ONLY, APPLY PER CARD. A card never writes; it hands the view the ONE write its
// Apply button sends (`write(value)` -> { method, path, body } | null), and the view sends it through the same
// send-then-refresh path a drag uses — the rail has no second path to the store, and there is no 'Apply all'. A card with
// several independent lines (unbound, gates) gives each line its own Apply; the order card's single Apply sends the next
// ONE write of the ladder and the card re-derives from the refreshed release, so a three-step ladder is three clicks.
//
// Everything the model says is untrusted: ids are checked against the release's own rows, a line that names a stage or an
// item this release does not have is dropped and FLAGGED (the card says so), the rest is kept. Text goes to the page
// through text nodes only (the view's el()).

import { checks as modelChecks, dropOutcome, canMove } from './releaseBuilderModel.js';
import { SUGGESTION_FENCE } from './askAiTemplates.js'; // the word the prompt asks the fence to carry

const enc = encodeURIComponent;
const isLane = (s) => s.ordinal == null;
const goalPath = (goal) => `/api/work/goals/${enc(goal.goal_id)}`;
const taskGoal = (t) => t.resolved_goal_id ?? t.goal_id ?? null;
const LIVE = (x) => x.status !== 'done' && x.status !== 'cancelled' && x.status !== 'deferred' && x.status !== 'superseded' && x.status !== 'abandoned';
const stageName = (s) => (isLane(s) ? `the lane ${s.title}` : `stage ${s.ordinal} ${s.title}`);

// --- the one confirm a stage removal asks (the stage card's Remove and the rail's empty-stage card share it) -------------
export function removeStageQuestion(stage) {
  return {
    title: `Remove ${stageName(stage)}?`,
    body: 'A planned stage with nothing bound to it is removed with its computed gate rows.',
    confirmLabel: 'Remove',
    danger: true,
  };
}

// --- the note draft handoff ('Use draft') ------------------------------------------------------------------------------
// The release-note editor lives on the release page, not on the builder. 'Use draft' leaves the draft here and goes to the
// page; the page opens its editor on it, UNSAVED (the PATCH stays on that editor's Save). Taken once.
const noteDrafts = new Map();
export function stashNoteDraft(goalId, markdown) { noteDrafts.set(String(goalId), String(markdown ?? '')); }
export function takeNoteDraft(goalId) {
  const key = String(goalId);
  if (!noteDrafts.has(key)) return null;
  const text = noteDrafts.get(key);
  noteDrafts.delete(key);
  return text;
}

// --- cards from the computed checks ------------------------------------------------------------------------------------
// A card: { id, source: 'check', kind, label, title, why, input: null | 'stage' | 'title', write(value) -> write | null,
//           blocked, ask?, errKey?, ok }
//   input 'stage'  Apply needs a stage picked on the card (value = stage id) — a plan or loose task in no stage;
//   input 'title'  Apply needs the manual check's wording typed on the card (value = the title);
//   input null     Apply is fixed (Open release, Remove the empty stage, renumber).
const CHECK_LABEL = {
  'release-planned': 'check · release',
  'unbound-plan': 'check · plan',
  'unbound-task': 'check · task',
  'empty-stage': 'check · empty',
  'ordinal-gap': 'check · order',
  'no-manual-check': 'check · gate',
};

export function checkCards(goal, plans = [], tasks = []) {
  const stages = goal.stages ?? [];
  return modelChecks(goal, plans, tasks).map((c) => {
    const base = {
      id: `check:${c.kind}:${c.subject.kind}:${c.subject.id}`, source: 'check', kind: c.kind, label: CHECK_LABEL[c.kind] ?? 'check',
      subject: c.subject, why: c.text, input: null, blocked: '', ok: 'Applied.',
    };
    switch (c.kind) {
      case 'release-planned':
        // The release card's own Open release write (releaseLifecycleControl -> openRelease(goal)): same object, same key.
        return { ...base, title: 'The release is planned', why: 'Its stages cannot open until the release is current.', input: null, write: () => c.apply, blocked: c.apply ? '' : 'a release opens from planned', ok: 'Release opened.' };
      case 'unbound-plan':
      case 'unbound-task': {
        const plan = c.kind === 'unbound-plan';
        const row = plan ? plans.find((p) => p.plan_id === c.subject.id) : tasks.find((t) => t.task_id === c.subject.id);
        return {
          ...base, title: plan ? `Plan ${c.subject.title} is in no stage` : `Task ${c.subject.title} is in no stage`, input: 'stage', ok: 'Bound.',
          why: `${plan ? 'It' : 'This loose task'} counts for the release gate only — pick the stage or lane it belongs in.`,
          write: (stageId) => (row && stages.some((s) => s.stage_id === stageId) ? writeOf(dropOutcome({ item: { ...row, kind: plan ? 'plan' : 'task' }, to: stageId, goal })) : null),
        };
      }
      case 'empty-stage': {
        const stage = stages.find((s) => s.stage_id === c.subject.id);
        const planned = stage && stage.status === 'planned';
        return {
          ...base, title: `${stage ? stageName(stage) : c.subject.title} is empty`, input: null, ok: 'Stage removed.',
          why: 'Nothing is bound to it; removing a planned, empty stage loses nothing.',
          blocked: planned ? '' : 'only a planned stage can be removed', ask: stage ? removeStageQuestion(stage) : null,
          write: () => (planned ? { method: 'DELETE', path: `/api/work/stages/${enc(stage.stage_id)}`, body: undefined } : null),
        };
      }
      case 'ordinal-gap':
        return { ...base, title: 'The stage numbers skip', input: null, write: () => c.apply, blocked: c.apply ? '' : 'an open or passed stage keeps its number', ok: 'Stages renumbered.' };
      case 'no-manual-check': {
        const stage = c.subject.kind === 'stage' ? c.subject : null;
        return {
          ...base, title: stage ? `${stage.title} has no manual check` : 'The release has no manual check', input: 'title', ok: 'Check added.',
          why: `Only computed rows gate ${stage ? 'it' : 'the release'} — name what a Maintainer must confirm, if anything.`,
          write: (title) => gateWrite(goal, stage ? stage.id : null, title),
        };
      }
      default:
        return { ...base, title: c.text, write: () => c.apply };
    }
  });
}

function writeOf(out) {
  return out && !out.blocked && !out.noop && out.method ? { method: out.method, path: out.path, body: out.body } : null;
}

function gateWrite(goal, stageId, title) {
  const t = String(title ?? '').trim();
  if (!t) return null;
  return { method: 'POST', path: `${goalPath(goal)}/gates`, body: stageId ? { kind: 'manual', stageId, title: t } : { kind: 'manual', title: t } };
}

// --- reading the model's answer ----------------------------------------------------------------------------------------
// The LAST complete ```kaarne-suggestions fence of the answer (a fence may be longer than three backticks), or null.
export function extractBlock(answer) {
  const text = String(answer ?? '');
  const re = new RegExp(`(\`{3,})${SUGGESTION_FENCE}[^\\n]*\\n([\\s\\S]*?)\\n[ \\t]*\\1[ \\t]*(?=\\n|$)`, 'g');
  let last = null;
  for (let m = re.exec(text); m; m = re.exec(text)) last = m[2];
  return last;
}

const UNREADABLE = (why) => ({
  id: 'ai:unreadable', source: 'ai', kind: 'unreadable', label: 'suggestion', title: 'Could not read the suggestion',
  why, lines: [], dropped: [], flags: [why],
});

// parseSuggestions(answer, { goal, plans, tasks }) -> { cards, flags }
//   cards  order | unbound | gates | note cards (in that order), or the one 'unreadable' card;
//   flags  every line that was dropped, in words (also on the card it came from).
// Lines are validated against the release's own rows: stage ids of goal.stages, plans of this release, loose tasks of it.
export function parseSuggestions(answer, { goal, plans = [], tasks = [] } = {}) {
  let data;
  try {
    const raw = extractBlock(answer);
    if (raw == null) return one(UNREADABLE('the answer has no complete ```kaarne-suggestions block'));
    data = JSON.parse(raw);
  } catch {
    return one(UNREADABLE('the ```kaarne-suggestions block is not valid JSON'));
  }
  if (!data || typeof data !== 'object' || Array.isArray(data)) return one(UNREADABLE('the block is not a JSON object'));
  try {
    return build(data, goal, plans, tasks);
  } catch {
    return one(UNREADABLE('the block does not have the expected shape'));
  }
}

function one(card) { return { cards: [card], flags: card.flags }; }

function build(data, goal, plans, tasks) {
  const stages = goal.stages ?? [];
  const stageOf = (id) => stages.find((s) => s.stage_id === id) ?? null;
  const cards = [];
  const flags = [];
  const flag = (card, why) => { card.dropped.push(why); flags.push(why); };
  const list = (v, name) => {
    if (v == null) return [];
    if (Array.isArray(v)) return v;
    flags.push(`“${name}” is not a list — ignored`);
    return [];
  };

  // order: [{ stageId, ordinal | null }]
  const orderIn = list(data.order, 'order');
  if (orderIn.length) {
    const card = { id: 'ai:order', source: 'ai', kind: 'order', label: 'order', title: 'The ladder the thread proposes', lines: [], dropped: [] };
    const seen = new Set();
    for (const l of orderIn) {
      const stage = stageOf(l?.stageId);
      const to = l?.ordinal === null ? null : Number.isInteger(l?.ordinal) && l.ordinal > 0 ? l.ordinal : undefined;
      if (!stage) { flag(card, `order: no stage “${String(l?.stageId ?? '')}” in this release — line dropped`); continue; }
      if (to === undefined) { flag(card, `order: ${stage.title} has no usable number — line dropped`); continue; }
      if (seen.has(stage.stage_id)) { flag(card, `order: ${stage.title} is named twice — the second line dropped`); continue; }
      const block = canMove(stage);
      if (!block.ok) { flag(card, `order: ${stage.title} is ${stage.status} and keeps its place — line dropped`); continue; }
      const taken = card.lines.find((x) => to != null && x.to === to);
      if (taken) { flag(card, `order: number ${to} is proposed for ${taken.stageTitle} and ${stage.title} — second line dropped`); continue; }
      seen.add(stage.stage_id);
      card.lines.push({ stageId: stage.stage_id, stageTitle: stage.title, from: stage.ordinal ?? null, to });
    }
    if (card.lines.length || card.dropped.length) cards.push(card);
  }

  // unbound: [{ id, kind: 'plan' | 'task', stageId }]
  const unboundIn = list(data.unbound, 'unbound');
  if (unboundIn.length) {
    const card = { id: 'ai:unbound', source: 'ai', kind: 'unbound', label: 'bind', title: 'Where the unbound items fit', lines: [], dropped: [] };
    for (const l of unboundIn) {
      const stage = stageOf(l?.stageId);
      const isPlan = l?.kind === 'plan';
      if (l?.kind !== 'plan' && l?.kind !== 'task') { flag(card, `bind: “${String(l?.kind ?? '')}” is neither a plan nor a task — line dropped`); continue; }
      const row = isPlan
        ? plans.find((p) => p.plan_id === l.id && p.goal_id === goal.goal_id && LIVE(p))
        : tasks.find((t) => t.task_id === l.id && !t.plan_id && taskGoal(t) === goal.goal_id && LIVE(t));
      if (!row) { flag(card, `bind: no ${l.kind} “${String(l?.id ?? '')}” in this release — line dropped`); continue; }
      if (!stage) { flag(card, `bind: no stage “${String(l?.stageId ?? '')}” in this release — ${row.title} left alone`); continue; }
      const out = dropOutcome({ item: { ...row, kind: l.kind }, to: stage.stage_id, goal });
      card.lines.push({
        id: l.id, kind: l.kind, title: row.title, stageId: stage.stage_id, stageTitle: stage.title,
        done: Boolean(out.noop), write: writeOf(out),
      });
    }
    if (card.lines.length || card.dropped.length) cards.push(card);
  }

  // gates: [{ stageId | null, title }]
  const gatesIn = list(data.gates, 'gates');
  if (gatesIn.length) {
    const card = { id: 'ai:gates', source: 'ai', kind: 'gates', label: 'gates', title: 'Manual checks the release should name', lines: [], dropped: [] };
    for (const l of gatesIn) {
      const title = typeof l?.title === 'string' ? l.title.trim() : '';
      const stage = l?.stageId == null ? null : stageOf(l.stageId);
      if (!title) { flag(card, 'gates: a check with no title — line dropped'); continue; }
      if (l?.stageId != null && !stage) { flag(card, `gates: no stage “${String(l.stageId)}” in this release — “${title}” dropped`); continue; }
      const have = (stage ? stage.gates : goal.gates ?? []) ?? [];
      card.lines.push({
        stageId: stage ? stage.stage_id : null, stageTitle: stage ? stage.title : null, title,
        done: have.some((g) => g.kind === 'manual' && String(g.title).trim() === title),
        write: gateWrite(goal, stage ? stage.stage_id : null, title),
      });
    }
    if (card.lines.length || card.dropped.length) cards.push(card);
  }

  // note: markdown
  if (data.note != null) {
    if (typeof data.note === 'string' && data.note.trim()) {
      cards.push({ id: 'ai:note', source: 'ai', kind: 'note', label: 'draft', title: 'Release note draft', markdown: data.note, lines: [], dropped: [] });
    } else {
      flags.push('note: not a text — ignored');
    }
  }
  if (!cards.length) return one(UNREADABLE(flags[0] ?? 'the block holds no order, bind, gate or note suggestion'));
  return { cards, flags };
}

// --- the order card's next write ---------------------------------------------------------------------------------------
// orderStep(goal, lines) -> { write, remaining, blocked }  (write null when nothing is left or the next step is blocked)
//   * every line already where it says -> remaining 0;
//   * a pure reorder of EVERY ordered stage (no stage changes kind) -> ONE PUT /stages/order, which finishes the card;
//   * otherwise the ladder is walked one write at a time, PATCH {ordinal} on the stage whose target number is free (a stage
//     that becomes a lane first, since that frees a number). The card is re-derived after each refresh, so it is stateless.
export function orderStep(goal, lines = []) {
  const stages = goal.stages ?? [];
  const live = lines
    .map((l) => ({ ...l, stage: stages.find((s) => s.stage_id === l.stageId) }))
    .filter((l) => l.stage && canMove(l.stage).ok);
  const pending = live.filter((l) => (l.stage.ordinal ?? null) !== l.to);
  if (!pending.length) return { write: null, remaining: 0, blocked: '' };

  const ordered = stages.filter((s) => !isLane(s));
  const pure = live.every((l) => (l.to == null) === isLane(l.stage))
    && ordered.every((s) => live.some((l) => l.stageId === s.stage_id));
  if (pure) {
    const ids = live.filter((l) => l.to != null).sort((a, b) => a.to - b.to).map((l) => l.stageId);
    return { write: { method: 'PUT', path: `${goalPath(goal)}/stages/order`, body: { stageIds: ids } }, remaining: 1, blocked: '' };
  }
  const holder = (n, except) => stages.find((s) => s.ordinal === n && s.stage_id !== except);
  const toLane = pending.find((l) => l.to == null);
  const next = toLane ?? [...pending].sort((a, b) => a.to - b.to).find((l) => !holder(l.to, l.stageId));
  if (!next) {
    const l = pending[0];
    return { write: null, remaining: pending.length, blocked: `number ${l.to} is held by ${holder(l.to, l.stageId).title} — move that one first` };
  }
  return {
    write: { method: 'PATCH', path: `/api/work/stages/${enc(next.stageId)}`, body: { ordinal: next.to } },
    remaining: pending.length, blocked: '',
  };
}
