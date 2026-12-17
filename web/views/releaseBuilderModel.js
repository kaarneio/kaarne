// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure model behind the Release Builder
// (#/work/goals/:id/build): which write a drop makes, what a "bind any plan" tray lists, which steps of
// release setup are still open, and when a release may be opened or sent back to planned. No DOM and no
// imports, so `node --test` loads it as it is; the view maps every result onto buttons and drags.
//
// Rules: a reorder is ONE PUT /api/work/goals/:id/stages/order
// {stageIds} that renumbers, never a PATCH-ordinal shuffle; an ordinal is never typed — a stage is added "next" or as a
// lane. A release goes back to planned only while no stage is open.
//
// Write shape everywhere: { method, path, body }. The routes are these and nothing else:
//   PATCH  /api/work/plans/:id            {stage_id} | {goal_id, stage_id}
//   PATCH  /api/work/tasks/:id            {stage_id} | {goal_id, stage_id}
//   PATCH  /api/work/stages/:id           {ordinal: null | n}
//   PUT    /api/work/goals/:id/stages/order {stageIds}
//   PATCH  /api/work/goals/:id            {status: 'current' | 'planned'}
//
// Refusal wordings (canMove / canBackToPlanned) are copied from the store (WorkStore.cpp).

// --- stages (local copies of releaseParts.js's helpers: that module pulls in the DOM) ------------------
const isLane = (stage) => stage.ordinal == null;
const byOrdinal = (a, b) => a.ordinal - b.ordinal;
const orderedOf = (goal) => (goal.stages ?? []).filter((s) => !isLane(s)).sort(byOrdinal);
const stageLabel = (s) => `'${s.title}'` + (s.ordinal != null ? ` (stage ${s.ordinal})` : ' (lane)');
const enc = encodeURIComponent;
const goalPath = (goal) => `/api/work/goals/${enc(goal.goal_id)}`;
const lifecycleOf = (goal) => goal.lifecycle ?? (goal.status === 'current' ? 'open' : goal.status);

// "Add stage" pre-fill: the next free ordinal after the highest ordered stage (goalStages.nextOrdinal).
export function nextOrdinal(goal) {
  const ordinals = (goal.stages ?? []).map((s) => s.ordinal).filter((o) => o != null);
  return ordinals.length ? Math.max(...ordinals) + 1 : 1;
}

// The POST /api/work/goals/:id/stages body of "Add": the number is never typed — 'ordered' takes the next free
// one, 'lane' none.
export function addBody(kind, title, goal) {
  return { title: String(title ?? '').trim(), ordinal: kind === 'ordered' ? nextOrdinal(goal) : null };
}

// --- drops ---------------------------------------------------------------------------------------------
// dropOutcome({ item, from, to, index, goal }) -> exactly one write:
//   { method, path, body, crossGoal, noop }                        (+ `liftFirst` for a lane dropped into the ordered row)
//   { method: null, path: null, body: null, blocked: <reason> }    (a stage that may not move — canMove)
// item  a plan row (plan_id), a task row (task_id) or a stage row (stage_id) — or any of them with `kind`.
// to    'tray' (the "in no stage" tray) | 'ordered' (the ordered row) | 'lanes' (the lanes row) | a stage id
//       | { stageId } | { zone }.   index  the position in the ordered row the stage lands at (clamped).
// from  accepted for the view's convenience; the outcome reads the item's own goal/stage, never `from`.
const kindOf = (item) => item.kind ?? (item.task_id ? 'task' : item.plan_id ? 'plan' : 'stage');
const ZONES = new Set(['tray', 'ordered', 'lanes']);
function target(to) {
  if (to && typeof to === 'object') return to.zone ?? to.stageId ?? to.stage_id ?? to.id ?? null;
  return to ?? null;
}

export function dropOutcome({ item, to, index = 0, goal }) {
  const kind = kindOf(item);
  const dest = target(to);
  if (kind === 'stage') return dropStage(item, dest, index, goal);

  const stageId = dest === 'tray' || dest == null ? null : dest;
  if (stageId !== null && !(goal.stages ?? []).some((s) => s.stage_id === stageId)) {
    return { method: null, path: null, body: null, blocked: `stage \`${stageId}\` is not a stage of this release` };
  }
  const inThis = kind === 'plan' ? item.goal_id === goal.goal_id : resolvedGoal(item) === goal.goal_id;
  const was = kind === 'plan' ? item.goal_id : resolvedGoal(item);
  const body = inThis ? { stage_id: stageId } : { goal_id: goal.goal_id, stage_id: stageId };
  const id = kind === 'plan' ? item.plan_id : item.task_id;
  const sameStage = inThis && (kind === 'plan' ? item.stage_id : (item.resolved_stage_id ?? item.stage_id)) === stageId;
  return {
    method: 'PATCH',
    path: `/api/work/${kind === 'plan' ? 'plans' : 'tasks'}/${enc(id)}`,
    body,
    crossGoal: Boolean(was) && !inThis,
    noop: sameStage,
  };
}
const resolvedGoal = (task) => task.resolved_goal_id ?? task.goal_id ?? null;

// What a target says to a plan or a task in the air — the look only, never a client-side refusal: a drop
// on a passed stage still goes to the store, whose answer shows inline. 'same' = the row already sits there.
// The wording is the store's (WorkStore.cpp, check_stage_accepts_binding).
export const STAGE_PASSED = 'stage has passed — reopen it or descope the plan';
export function dropAffordance({ item, to, goal }) {
  const out = dropOutcome({ item, to, goal });
  if (out.blocked) return { state: 'refuse', hint: out.blocked };
  if (out.noop) return { state: 'same', hint: '' };
  if (to === 'tray') return { state: 'accept', hint: 'drop here: no stage' };
  const stage = (goal.stages ?? []).find((s) => s.stage_id === to);
  return stage?.status === 'passed' ? { state: 'refuse', hint: STAGE_PASSED } : { state: 'accept', hint: 'drop here' };
}

function dropStage(stage, dest, index, goal) {
  const block = canMove(stage);
  if (!block.ok) return { method: null, path: null, body: null, blocked: block.reason };
  const stagePath = `/api/work/stages/${enc(stage.stage_id)}`;
  if (dest === 'lanes') {
    return { method: 'PATCH', path: stagePath, body: { ordinal: null }, crossGoal: false, noop: isLane(stage) };
  }
  if (dest !== 'ordered') {
    return { method: null, path: null, body: null, blocked: 'a stage is dropped into the ordered row or the lanes row' };
  }
  const rest = orderedOf(goal).filter((s) => s.stage_id !== stage.stage_id);
  const at = Math.max(0, Math.min(Number.isInteger(index) ? index : rest.length, rest.length));
  const ids = rest.map((s) => s.stage_id);
  ids.splice(at, 0, stage.stage_id);
  const out = {
    method: 'PUT',
    path: `${goalPath(goal)}/stages/order`,
    body: { stageIds: ids },
    crossGoal: false,
    noop: !isLane(stage) && orderedOf(goal).every((s, i) => s.stage_id === ids[i]),
  };
  // The store's order lists the ordered stages only (a lane in it is refused), so a lane becomes ordered first
  // — at the next free number — and the PUT then renumbers it into place.
  if (isLane(stage)) out.liftFirst = { method: 'PATCH', path: stagePath, body: { ordinal: nextOrdinal(goal) } };
  return out;
}

// The kind toggle on a stage card: ordered → lane = PATCH {ordinal: null}; lane → ordered = PATCH {ordinal: next}
// (appended after the last ordered stage — the same two writes a drop onto the other row makes, minus the PUT).
export function flipKind(stage, goal) {
  const block = canMove(stage);
  if (!block.ok) return { method: null, path: null, body: null, blocked: block.reason };
  return {
    method: 'PATCH',
    path: `/api/work/stages/${enc(stage.stage_id)}`,
    body: { ordinal: isLane(stage) ? nextOrdinal(goal) : null },
    crossGoal: false,
    noop: false,
  };
}

// An open or passed stage keeps its kind and its number (store: a stage changes its kind or number only while planned).
export function canMove(stage) {
  const status = stage.status === 'current' ? 'open' : stage.status;
  if (status === 'open' || status === 'passed') {
    return { ok: false, reason: `a stage changes its kind or number only while planned (it is ${status})` };
  }
  return { ok: true, reason: '' };
}

// --- the release's own lifecycle -----------------------------------------------------------------------
export function canOpenRelease(goal) {
  const life = lifecycleOf(goal);
  return life === 'planned' ? { ok: true, reason: '' } : { ok: false, reason: `a release opens from planned (it is ${life})` };
}

export function openRelease(goal) {
  return canOpenRelease(goal).ok ? { method: 'PATCH', path: goalPath(goal), body: { status: 'current' } } : null;
}

// Current → planned only while no stage is open.
export function canBackToPlanned(goal) {
  const life = lifecycleOf(goal);
  if (life !== 'open') return { ok: false, reason: `only an open release goes back to planned (it is ${life})` };
  const open = (goal.stages ?? []).find((s) => s.status === 'open' || s.status === 'current');
  if (open) return { ok: false, reason: `a release goes back to planned only while no stage is open — ${open.title} is open` };
  return { ok: true, reason: '' };
}

export function backToPlanned(goal) {
  return canBackToPlanned(goal).ok ? { method: 'PATCH', path: goalPath(goal), body: { status: 'planned' } } : null;
}

// --- "All plans": bind any plan or loose task of the workspace -------------------------------------------
const taskLive = (t) => t.status !== 'done' && t.status !== 'cancelled' && t.status !== 'deferred' && t.status !== 'superseded';
const planLive = (p) => p.status === 'draft' || p.status === 'active';

// [{ group: { goal_id, title } | null, plans, tasks }] — 'No release' (null) first, then the goals by title;
// a member already in `goal` carries here: true and stageTitle (null = in no stage of it).
export function allPlans({ plans = [], tasks = [], goals = [], goal, query = '' }) {
  const needle = String(query ?? '').trim().toLowerCase();
  const match = (row) => !needle || String(row.title ?? '').toLowerCase().includes(needle) || (row.ordinal != null && String(row.ordinal).includes(needle));
  const stageTitle = (id) => (id ? (goal.stages ?? []).find((s) => s.stage_id === id)?.title ?? null : null);
  const groups = new Map(); // goal_id | '' -> { group, plans, tasks }
  const slot = (goalId) => {
    const key = goalId ?? '';
    if (!groups.has(key)) {
      const g = goalId ? goals.find((x) => x.goal_id === goalId) : null;
      groups.set(key, { group: goalId ? { goal_id: goalId, title: g?.title ?? goalId } : null, plans: [], tasks: [] });
    }
    return groups.get(key);
  };
  for (const p of plans) {
    if (!planLive(p) || !match(p)) continue;
    const here = Boolean(goal) && p.goal_id === goal.goal_id;
    slot(p.goal_id ?? null).plans.push({ ...p, here, stageTitle: here ? stageTitle(p.stage_id) : null });
  }
  for (const t of tasks) {
    if (t.plan_id || !taskLive(t) || !match(t)) continue; // a plan's task rides with its plan
    const here = Boolean(goal) && (t.goal_id ?? null) === goal.goal_id;
    slot(t.goal_id ?? null).tasks.push({ ...t, here, stageTitle: here ? stageTitle(t.stage_id) : null });
  }
  return [...groups.values()].sort((a, b) => {
    if (!a.group) return -1;
    if (!b.group) return 1;
    return a.group.title.localeCompare(b.group.title);
  });
}

// --- the "what is still open" checklist --------------------------------------------------------------------
// checks(goal, plans, tasks) -> [{ kind, subject: { kind, id, title }, text, apply: write | null }]
//   release-planned  the stages cannot open until the release is current          apply: openRelease
//   unbound-plan     a plan of the release in no stage
//   unbound-task     a loose task of the release in no stage
//   empty-stage      a stage with no plan and no task in it
//   ordinal-gap      the ordered stages skip numbers                                apply: the renumbering PUT (when every ordered stage is planned)
//   no-manual-check  a stage (or the release) with no manual check on its gate
export function checks(goal, plans = [], tasks = []) {
  const out = [];
  const stages = goal.stages ?? [];
  const release = { kind: 'release', id: goal.goal_id, title: goal.title };

  if (lifecycleOf(goal) === 'planned') {
    out.push({
      kind: 'release-planned', subject: release,
      text: 'the release is planned — its stages cannot open until the release is current',
      apply: openRelease(goal),
    });
  }
  const myPlans = plans.filter((p) => p.goal_id === goal.goal_id && p.status !== 'done' && p.status !== 'superseded' && p.status !== 'abandoned');
  for (const p of myPlans) {
    if (p.stage_id) continue;
    out.push({ kind: 'unbound-plan', subject: { kind: 'plan', id: p.plan_id, title: p.title }, text: `plan ${p.title} is in no stage`, apply: null });
  }
  const myTasks = tasks.filter((t) => !t.plan_id && resolvedGoal(t) === goal.goal_id && taskLive(t));
  for (const t of myTasks) {
    if (t.stage_id) continue;
    out.push({ kind: 'unbound-task', subject: { kind: 'task', id: t.task_id, title: t.title }, text: `task ${t.title} is in no stage`, apply: null });
  }
  for (const s of stages) {
    const subject = { kind: 'stage', id: s.stage_id, title: s.title };
    const hasPlan = plans.some((p) => p.stage_id === s.stage_id && p.goal_id === goal.goal_id);
    const hasTask = tasks.some((t) => (t.resolved_stage_id ?? t.stage_id) === s.stage_id);
    if (!hasPlan && !hasTask && s.status !== 'passed') {
      out.push({ kind: 'empty-stage', subject, text: `${stageLabel(s)} has no plan or task in it`, apply: null });
    }
  }
  const ordered = orderedOf(goal);
  const used = new Set(ordered.map((s) => s.ordinal));
  const missing = [];
  for (let n = 1; n < (ordered.length ? ordered[ordered.length - 1].ordinal : 0); n += 1) if (!used.has(n)) missing.push(n);
  if (missing.length) {
    const unused = missing.length === 1 ? `${missing[0]}` : missing.length === (ordered[ordered.length - 1].ordinal - 1) ? `1–${missing[missing.length - 1]}` : missing.join(', ');
    const last = ordered[ordered.length - 1];
    out.push({
      kind: 'ordinal-gap', subject: release,
      text: `stage ${last.ordinal} stands with ${unused} unused — renumber the ordered stages 1…${ordered.length}`,
      apply: ordered.every((s) => s.status === 'planned') ? { method: 'PUT', path: `${goalPath(goal)}/stages/order`, body: { stageIds: ordered.map((s) => s.stage_id) } } : null,
    });
  }
  for (const s of stages) {
    if (s.status === 'passed') continue;
    if (!(s.gates ?? []).some((g) => g.kind === 'manual')) {
      out.push({ kind: 'no-manual-check', subject: { kind: 'stage', id: s.stage_id, title: s.title }, text: `${stageLabel(s)} has no manual check on its gate`, apply: null });
    }
  }
  if (!(goal.gates ?? []).some((g) => g.kind === 'manual')) {
    out.push({ kind: 'no-manual-check', subject: release, text: 'the release has no manual check on its gate', apply: null });
  }
  return out;
}
