// SPDX-License-Identifier: AGPL-3.0-or-later
// The Release Builder
// (#/work/goals/:id/build): one canvas where a release is SET UP. The release card, the ordered stages as numbered columns left → right,
// the lanes beneath ('Lanes — in parallel', ∥, never a number), the "In this release, in no stage" tray,
// the All plans tray (bind ANY plan or loose task of the workspace), the release-level
// gates, and the AI rail's column ("Think it through"): the computed check cards, a composer that opens the Ask AI
// thread, and the cards read back from the thread's fenced kaarne-suggestions block.
//
// Rules (binding): two kinds, two shapes; the number is never typed (Add offers the kind,
// a drag renumbers); one sentence per kind where the choice is made; the builder sets up, the Stages page
// operates (no open / pass / approve here — Open release is the one lifecycle move); every
// write is ONE existing verb, saved as you go, and a store refusal shows inline under the control it answers.
//
// Every gesture asks the pure model (releaseBuilderModel.js) for its write — dropOutcome, flipKind, addBody,
// openRelease, backToPlanned — sends exactly that, then re-reads GET /api/work/goals, GET /api/work/plans?workspace=
// and GET /api/work/tasks?plan=none&workspace= and redraws: a refused drop re-reads too, so the card is back
// where the store has it, with the store's text under it. The one two-write gesture is the model's own: a lane dropped
// into the ordered row is lifted to the next number first (the store's order lists ordered stages only), then the
// ONE PUT order renumbers; when that PUT is refused the lift is undone (PATCH {ordinal: null}).
//
// Drag-and-drop is HTML5 (dragstart / dragover / drop): the dragged row lives in this module's closure (the
// dataTransfer carries its id for the browser's sake); a drop target lights (.rb-hot) and a stage over an ordered
// column shows an insertion marker on the side it would land. While a plan or a task is in the air every target says what it
// would do (data-drop accept | refuse | same, dropAffordance; the hint is CSS, so nothing moves under the pointer). Every drag has a keyboard / no-drag twin: the kind
// control on each stage, and the "Bind to…" menu on every plan and task row (the trays and the stage cards), since
// an HTML5 drag does not reach the page in every shell.
//
// The AI rail (suggest-only, Apply per card): a card never writes; its Apply hands this page's own
// run() the ONE write the card names (releaseSuggestions.js), so the rail has no second path to the store. There is no
// 'Apply all'. The model is never called from here: the composer only opens the thread with the prompt prefilled, and the
// user presses Send in the thread.
//
// Server data is agent-authored and untrusted: every string goes in through el()'s text nodes.

import { api } from '../api.js';
import { notify } from '../ui/notices.js';
import { el, replace, breadcrumb, notice, badge } from '../dom.js';
import { pageHeader, panelPage, headedPanel, CARDS_V2_CLASSES } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { confirm as confirmDialog } from '../ui/dialog.js';
import { openDraft, draftWrites } from './goalStages.js';
import {
  isLane, stageGateCounts, stageChecks, gateCheck, checkRow, gateStrip, canWriteGoal, verChip, lifecycleBadge,
  cleanGoals, planCounts, releaseLifecycleControl,
} from './releaseParts.js';
import { nextOrdinal, addBody, dropOutcome, dropAffordance, flipKind, canMove, allPlans, checks as modelChecks } from './releaseBuilderModel.js';
import { checkCards, parseSuggestions, orderStep, removeStageQuestion, stashNoteDraft } from './releaseSuggestions.js';
import { releaseBuilderPrompt } from './askAiTemplates.js';
import { askAI } from './quickChat.js';
import { lastAssistantAnswer, onAssistantAnswer } from './quickChatTenant.js';

const enc = encodeURIComponent;
const LIVE_PLAN = (p) => p.status !== 'done' && p.status !== 'superseded' && p.status !== 'abandoned';
const GONE_PLAN = (p) => p.status === 'superseded' || p.status === 'abandoned';
const OPEN_TASK = (t) => t.status !== 'done' && t.status !== 'cancelled' && t.status !== 'deferred' && t.status !== 'superseded';
const taskGoal = (t) => t.resolved_goal_id ?? t.goal_id ?? null;
const taskStage = (t) => t.resolved_stage_id ?? t.stage_id ?? null;

// --- pure pieces (web/releaseBuilder.test.mjs drives them) ---------------------------------------------------

// One sentence per kind, on screen where the choice is made.
export function kindSentence(kind, n) {
  if (kind === 'lane') return 'A lane opens whenever the release is open and blocks no stage.';
  return n > 1
    ? `Stage ${n} opens only after stage ${n - 1} has passed; one ordered stage is open at a time.`
    : 'Stage 1 opens first; one ordered stage is open at a time.';
}

// "13 — Installer first-run config" -> { n: '13', rest: 'Installer first-run config' }; a plan whose title carries
// no short number keeps its ordinal (if any) and its whole title.
export function planNum(p) {
  const m = /^([A-Za-z0-9][A-Za-z0-9.-]{0,7}) — (.+)$/.exec(String(p?.title ?? ''));
  if (m) return { n: m[1], rest: m[2] };
  return { n: p?.ordinal != null ? String(p.ordinal) : '', rest: String(p?.title ?? '') };
}

// The board of one release out of the three feeds: its ordered stages (by number) and lanes, what sits in each
// stage (plans of this release whose stage it is; loose tasks whose stage it is), and the "in no stage" tray.
export function boardOf(goal, plans = [], tasks = []) {
  const stages = goal.stages ?? [];
  const ordered = stages.filter((s) => !isLane(s)).sort((a, b) => a.ordinal - b.ordinal);
  const lanes = stages.filter(isLane);
  const mine = plans.filter((p) => p.goal_id === goal.goal_id && !GONE_PLAN(p));
  const loose = tasks.filter((t) => !t.plan_id && taskGoal(t) === goal.goal_id);
  const members = new Map(stages.map((s) => [s.stage_id, {
    plans: mine.filter((p) => p.stage_id === s.stage_id),
    tasks: loose.filter((t) => taskStage(t) === s.stage_id && t.status !== 'cancelled' && t.status !== 'deferred'),
  }]));
  const trayLoose = loose.filter((t) => !taskStage(t));
  return {
    ordered, lanes, members,
    trayPlans: mine.filter((p) => !p.stage_id && LIVE_PLAN(p)),
    trayTasks: trayLoose.filter(OPEN_TASK),
    trayDone: trayLoose.filter((t) => !OPEN_TASK(t)),
    planTotal: mine.length,
    looseTotal: loose.length,
    looseDone: loose.filter((t) => t.status === 'done').length,
  };
}

// Where a stage dragged over an ordered column lands: its index in the ordered row WITHOUT the dragged stage
// (dropOutcome's `index`). Over itself it stays where it is.
export function insertIndex(orderedIds, draggedId, overId, after) {
  if (draggedId === overId) return Math.max(0, orderedIds.indexOf(draggedId));
  const rest = orderedIds.filter((id) => id !== draggedId);
  const at = rest.indexOf(overId);
  if (at < 0) return rest.length;
  return at + (after ? 1 : 0);
}

// One release field saved as you go: { body } (null when nothing changed) or { error }.
export function fieldPatch(goal, field, raw) {
  const value = String(raw ?? '').trim();
  if (field === 'title') {
    if (!value) return { body: null, error: 'a release needs a title' };
    return { body: value === goal.title ? null : { title: value }, error: '' };
  }
  if (field === 'tag') return { body: value === (goal.tag ?? '') ? null : { tag: value }, error: '' };
  if (field === 'summary') return { body: value === (goal.summary ?? '') ? null : { summary: value || null }, error: '' };
  return { body: null, error: `unknown field ${field}` };
}

// The "Bind to…" menu: this release's ordered stages (by number), then its lanes.
export function bindTargets(goal) {
  const stages = goal.stages ?? [];
  return [
    ...stages.filter((s) => !isLane(s)).sort((a, b) => a.ordinal - b.ordinal).map((s) => ({ stageId: s.stage_id, label: `№ ${s.ordinal} ${s.title}` })),
    ...stages.filter(isLane).map((s) => ({ stageId: s.stage_id, label: `∥ ${s.title}` })),
  ];
}

// The menu of one row: this release's stages minus the one the row already sits in, and "No stage" (the
// twin of the drag back to the tray) when it sits in one. A row of another release, or of none, only gets the stages.
export function rowBindTargets(goal, kind, row) {
  const targets = bindTargets(goal);
  if ((kind === 'plan' ? row.goal_id : taskGoal(row)) !== goal.goal_id) return targets;
  const at = kind === 'plan' ? row.stage_id : taskStage(row);
  if (!at) return targets;
  return [...targets.filter((t) => t.stageId !== at), { stageId: 'tray', label: 'No stage' }];
}

const releaseName = (g) => (g ? (g.tag ? `${g.title} (${g.tag})` : g.title) : 'no release');

// The one confirm() a cross-release bind asks: it names both releases.
export function crossGoalQuestion({ kind, row, from, to, stage }) {
  const what = kind === 'plan' ? `plan “${row.title}”` : `task “${row.title}”`;
  const where = stage ? (isLane(stage) ? `the lane ${stage.title}` : `stage ${stage.ordinal} ${stage.title}`) : 'no stage';
  return {
    title: `Move ${what} from ${releaseName(from)} to ${releaseName(to)}?`,
    body: `It leaves ${releaseName(from)} and joins ${releaseName(to)} in ${where}.`,
  };
}

// The writes one gesture sends: the model's outcome (a lane into the ordered row = its liftFirst, then the PUT).
export function writesOf(out) {
  if (!out || out.blocked || !out.method) return [];
  const one = { method: out.method, path: out.path, body: out.body };
  return out.liftFirst ? [out.liftFirst, one] : [one];
}

// Cards the reader dismissed stay hidden for the session (this module lives as long as the tab).
const dismissed = new Set();

const SEND = { POST: 'post', PATCH: 'patch', PUT: 'put', DELETE: 'del' };
function send(w) {
  const fn = api[SEND[w.method]];
  return w.method === 'DELETE' ? fn(w.path) : fn(w.path, w.body);
}

// --- the page ------------------------------------------------------------------------------------------------

export async function render(container, ctx) {
  const goalId = ctx.params[0];
  replace(ctx.crumbSlot, breadcrumb([
    { label: 'Work', onClick: () => ctx.navigate('#/work') },
    { label: 'Releases', onClick: () => ctx.navigate('#/work/releases') },
    { label: goalId, onClick: () => ctx.navigate(`#/work/goals/${goalId}`) },
    { label: 'Release builder' },
  ]));

  let goals = [];
  let goal = null;
  let plans = [];
  let loose = [];
  async function load() {
    goals = cleanGoals(await api.get('/api/work/goals', { fresh: true }));
    goal = goals.find((g) => g.goal_id === goalId) ?? null;
    if (!goal) return;
    const ws = goal.workspace_id ? `workspace=${enc(goal.workspace_id)}` : '';
    [plans, loose] = await Promise.all([
      api.get(`/api/work/plans${ws ? `?${ws}` : ''}`, { fresh: true }),
      api.get(`/api/work/tasks?plan=none${ws ? `&${ws}` : ''}`, { fresh: true }),
    ]);
  }
  try {
    await load();
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Release builder' }), errorNotice(e));
    return undefined;
  }
  if (!goal) {
    replace(container, pageHeader(ctx, { title: 'Release builder' }), notice('critical', `No goal ${goalId}.`));
    return undefined;
  }

  // What survives a redraw: the inline refusals (key -> error), the stage editors (openDraft), the manual checks being
  // typed, the gate boxes the reader folded / unfolded, the Add chooser, the All plans tray (open + query), an open
  // Bind to… menu.
  const errors = new Map();
  const drafts = new Map();   // stage_id | 'release' -> openDraft()
  const typing = new Map();   // stage_id | 'release' -> text
  const chooser = { kind: 'ordered', title: '' };
  const tray = { query: '' };
  let bindOpen = null;        // 'plan:<id>' | 'task:<id>'
  let busy = false;
  let drag = null;            // { kind, row }
  let canWrite = canWriteGoal(ctx, goal);
  let destroyed = false;
  let pagePanels = null;      // the panelPage of the current draw (its observer is released on the next draw and on teardown)
  // The AI rail: the thread this page opened, the answer read back from it, the composer's question. rail.node is the
  // <aside>; paintRail() refills it in place (an answer arriving never redraws the page under the reader's hands).
  const chat = ctx.quickChat ?? { askAI, lastAssistantAnswer, onAssistantAnswer };
  const rail = { node: null, asked: null, answer: null, complete: true, question: '', pick: new Map(), typed: new Map(), busyAsk: false };
  const railMsg = el('div', { class: 'rb-ai-msg', role: 'status' });
  const stopListening = chat.onAssistantAnswer?.((sessionId) => { if (rail.asked && sessionId === rail.asked) readAnswer(); });
  // dialog.js's confirm() — ctx.confirm is the test seam (the boardPeek.js precedent): same signature, Promise<boolean>.
  const ask = ctx.confirm ?? confirmDialog;

  const setErr = (key, e) => { errors.set(key, e); };
  const errSlot = (key) => {
    const e = errors.get(key);
    if (!e) return null;
    return el('div', { class: 'rb-err', role: 'alert', 'data-err': key },
      typeof e === 'string' ? notice('critical', e) : errorNotice(e));
  };

  // Send writes in order; the first refusal stops the rest. Then re-read and redraw whatever happened.
  async function run(writes, key, { ok = 'Saved.', undo = null, after = null } = {}) {
    if (busy || !writes.length) return false;
    busy = true;
    errors.clear();
    let failure = null;
    let sent = 0;
    try {
      for (const w of writes) { await send(w); sent += 1; }
      after?.();
    } catch (e) {
      failure = e;
      if (undo && sent > 0) { try { await send(undo); } catch { /* the re-read shows what the store holds */ } }
    }
    try {
      await load();
    } catch (e) {
      failure ??= e;
    }
    busy = false;
    canWrite = canWriteGoal(ctx, goal);
    for (const id of [...drafts.keys()]) if (id !== 'release' && !(goal.stages ?? []).some((s) => s.stage_id === id)) drafts.delete(id);
    if (failure) setErr(key, failure);
    else notify(ok, { variant: 'success', id: 'builder-save' });
    if (!destroyed) draw();
    return !failure;
  }

  // ---- drops ----------------------------------------------------------------------------------------------
  const stageById = (id) => (goal.stages ?? []).find((s) => s.stage_id === id) ?? null;
  async function dropOn(to, { index, key }) {
    const it = drag;
    drag = null;
    clearTargets();
    if (!it) return;
    await bind(it.kind, it.row, to, { index, key });
  }
  async function bind(kind, row, to, { index = 0, key } = {}) {
    clearHot();
    const out = dropOutcome({ item: { ...row, kind }, to, index, goal });
    const errKey = key ?? (kind === 'stage' ? `stage:${row.stage_id}` : typeof to === 'string' && to !== 'tray' ? `stage:${to}` : 'tray');
    if (out.blocked) {
      errors.clear();
      setErr(errKey, out.blocked);
      draw();
      return;
    }
    if (out.noop) { draw(); return; }
    if (out.crossGoal) {
      const fromId = kind === 'plan' ? row.goal_id : taskGoal(row);
      const q = crossGoalQuestion({ kind, row, from: goals.find((g) => g.goal_id === fromId) ?? { title: fromId }, to: goal, stage: stageById(to) });
      const yes = await ask({ title: q.title, body: q.body, confirmLabel: 'Move it here' });
      if (!yes) { draw(); return; }
    }
    const writes = writesOf(out);
    const undo = out.liftFirst ? { method: 'PATCH', path: out.liftFirst.path, body: { ordinal: null } } : null;
    bindOpen = null;
    await run(writes, errKey, { ok: kind === 'stage' ? 'Stage moved.' : 'Bound.', undo });
  }

  // Every target of a plan or task drag, rebuilt by draw(). A drag only sets attributes on them: a redraw would end the drag.
  const dropNodes = new Map(); // stage_id | 'tray' -> node
  function markTargets(kind, row) {
    for (const [to, node] of dropNodes) {
      const { state, hint } = dropAffordance({ item: { ...row, kind }, to, goal });
      node.setAttribute('data-drop', state);
      node.setAttribute('data-drop-hint', hint);
    }
  }
  function clearTargets() {
    for (const node of dropNodes.values()) { node.removeAttribute('data-drop'); node.removeAttribute('data-drop-hint'); }
  }

  let hot = [];
  function clearHot() {
    for (const n of hot) n.classList.remove('rb-hot', 'rb-ins-before', 'rb-ins-after');
    hot = [];
  }
  function light(node, ...cls) {
    if (!hot.includes(node)) hot.push(node);
    node.classList.add(...cls);
  }

  // A node the dragged thing may start from. `row` is read at dragstart (the closure holds the row of this draw).
  function draggable(node, kind, row, image = null) {
    node.setAttribute('draggable', 'true');
    node.addEventListener('dragstart', (ev) => {
      drag = { kind, row };
      try {
        ev.dataTransfer?.setData('text/plain', `${kind}:${row.stage_id ?? row.plan_id ?? row.task_id}`);
        if (ev.dataTransfer) ev.dataTransfer.effectAllowed = 'move';
        if (image && ev.dataTransfer?.setDragImage) ev.dataTransfer.setDragImage(image, 12, 12);
      } catch { /* a synthetic event's dataTransfer may be read-only */ }
      ev.stopPropagation?.();
      (image ?? node).classList.add('rb-dragging');
      if (kind !== 'stage') markTargets(kind, row);
    });
    node.addEventListener('dragend', () => {
      (image ?? node).classList.remove('rb-dragging');
      clearHot();
      clearTargets();
      drag = null;
    });
  }

  // A drop target. accept(drag) -> null (refuse) | (ev) => { to, index, key, cls[] } computed on dragover and on drop.
  function target(node, accept) {
    node.addEventListener('dragover', (ev) => {
      if (!drag) return;
      const how = accept(drag);
      if (!how) return;
      ev.preventDefault();
      ev.stopPropagation?.();
      if (ev.dataTransfer) { try { ev.dataTransfer.dropEffect = 'move'; } catch { /* read-only */ } }
      const at = how(ev);
      clearHot();
      light(node, 'rb-hot', ...(at.cls ?? []));
    });
    node.addEventListener('dragleave', (ev) => {
      if (ev.relatedTarget && node.contains(ev.relatedTarget)) return;
      node.classList.remove('rb-hot', 'rb-ins-before', 'rb-ins-after');
    });
    node.addEventListener('drop', (ev) => {
      if (!drag) return;
      const how = accept(drag);
      if (!how) return;
      ev.preventDefault();
      ev.stopPropagation?.();
      const at = how(ev);
      dropOn(at.to, at);
    });
  }

  // ---- small parts -------------------------------------------------------------------------------------------
  const handle = (label, disabledWhy = '') => el('span', {
    class: `rb-handle${disabledWhy ? ' off' : ''}`, 'aria-hidden': 'true', title: disabledWhy || label,
  });
  const num = (s) => (isLane(s)
    ? el('span', { class: 'rb-num lane', title: 'lane — runs in parallel, no number' }, '∥')
    : el('span', { class: 'rb-num ord', title: `stage ${s.ordinal}` }, String(s.ordinal)));

  function meter(p) {
    const c = planCounts(p);
    const fill = el('i');
    fill.style.width = `${c.total ? Math.round((100 * c.resolved) / c.total) : 0}%`;
    return [el('span', { class: `rb-meter${c.complete ? ' done' : ''}`, title: `${c.done} done · ${c.cancelled} cancelled${c.deferred > 0 ? ` · ${c.deferred} deferred` : ''} · ${c.open} open` }, fill), `${c.done}/${c.total}`];
  }

  // A plan card / task card (L4 row on the stage card's surface). `extra` goes at the right (the tray's Bind to…).
  // On a stage card and the in-no-stage tray only a draft says so (the mock-up); the All plans tray (`showStatus`) always shows it.
  function planCard(p, { extra = null, here = null, showStatus = false } = {}) {
    const { n, rest } = planNum(p);
    const node = el('div', {
      class: `rb-pc${here ? ' rb-here' : ''}`, 'data-plan': p.plan_id, 'aria-label': `plan ${p.title}`,
      title: 'drag onto a stage or a lane — PATCH /api/work/plans/:id {stage_id}',
    },
    handle('drag the plan'),
    el('span', { class: 'n' }, n),
    el('span', { class: 't' }, el('a', { href: `#/work/plans/${enc(p.plan_id)}` }, rest), here ? el('small', {}, here) : null),
    el('span', { class: 'r' }, p.status === 'draft' ? badge('neutral', 'draft') : !showStatus ? null : p.status === 'active' ? badge('info', 'active') : badge('good', p.status), meter(p), extra));
    if (canWrite) draggable(node, 'plan', p, node);
    return node;
  }
  function taskCard(t, { extra = null, here = null } = {}) {
    const node = el('div', {
      class: `rb-pc task${here ? ' rb-here' : ''}`, 'data-task': t.task_id, 'aria-label': `task ${t.title}`,
      title: 'a loose task (no plan) — drag onto a stage or a lane — PATCH /api/work/tasks/:id {stage_id}',
    },
    handle('drag the task'),
    el('span', { class: 'n' }, 'task'),
    el('span', { class: 't' }, t.title, el('small', { class: 'mono' }, here ? `${String(t.task_id).slice(0, 8)} · ${here}` : String(t.task_id).slice(0, 8))),
    el('span', { class: 'r' }, badge(t.status === 'in_progress' ? 'info' : 'neutral', String(t.status).replace('_', ' ')), extra));
    if (canWrite) draggable(node, 'task', t, node);
    return node;
  }

  // The kind control: № n stage | ∥ lane — the button of the other kind flips it (the model's flipKind).
  function kindControl(s) {
    const block = canMove(s);
    const why = !canWrite ? 'Needs a Maintainer' : block.reason;
    const lane = isLane(s);
    const flip = () => {
      const out = flipKind(s, goal);
      if (out.blocked) { errors.clear(); setErr(`stage:${s.stage_id}`, out.blocked); draw(); return; }
      run(writesOf(out), `stage:${s.stage_id}`, { ok: lane ? `${s.title} is stage ${out.body.ordinal}.` : `${s.title} is a lane.` });
    };
    const n = lane ? nextOrdinal(goal) : s.ordinal;
    return el('span', { class: 'rb-seg', role: 'group', 'aria-label': `Kind of ${s.title}` },
      el('button', {
        type: 'button', class: lane ? '' : 'on', 'aria-pressed': lane ? 'false' : 'true', disabled: Boolean(why) || !lane,
        'aria-label': lane ? `Make ${s.title} stage ${n}` : `${s.title} is stage ${n}`, title: why || (lane ? `make it ordered — it gets number ${n}` : 'an ordered stage'),
        onclick: flip,
      }, `№ ${n}`),
      el('button', {
        type: 'button', class: lane ? 'on' : '', 'aria-pressed': lane ? 'true' : 'false', disabled: Boolean(why) || lane,
        'aria-label': lane ? `${s.title} is a lane` : `Make ${s.title} a lane`, title: why || (lane ? 'a lane' : 'make it a lane — it drops its number'),
        onclick: flip,
      }, '∥'));
  }

  // ---- gate boxes ---------------------------------------------------------------------------------------------
  const tick = () => ({ can: canWrite, onToggle: (g) => run([{ method: 'PATCH', path: `/api/work/gates/${enc(g.gateId)}`, body: { ticked: g.state !== 'ticked' } }], `gates:${g.stageId ?? 'release'}`, { ok: g.state !== 'ticked' ? 'Gate ticked.' : 'Gate unticked.' }) });

  function removeGate(owner, g) {
    ask({ title: `Remove the manual check "${g.title}"?`, body: `It leaves the gate of ${owner}.`, confirmLabel: 'Remove check', danger: true })
      .then((yes) => {
        if (!yes) return;
        const d = drafts.get(g.stageId ?? 'release');
        run([{ method: 'DELETE', path: `/api/work/gates/${enc(g.gateId)}` }], `gates:${g.stageId ?? 'release'}`, {
          ok: 'Check removed.', after: () => { if (d) delete d.gates[g.gateId]; },
        });
      });
  }

  // The rows of a gate box: computed rows read-only, manual rows tickable (or, in the editor, renameable + Remove),
  // the review row, and the manual check being typed.
  function gateRows({ key, rowsOf, owner, draft }) {
    const rows = rowsOf().map((c) => {
      if (draft && c.kind === 'man') {
        const input = el('input', { type: 'text', class: 'check-title-input', 'aria-label': `Rename check ${c.gate.title}`, value: draft.gates[c.gateId] ?? c.title });
        input.addEventListener('input', () => { draft.gates[c.gateId] = input.value; });
        const remove = el('button', {
          class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Remove check ${c.gate.title}`, title: 'Remove this manual check (asks first)',
          onclick: () => removeGate(owner, c.gate),
        }, 'Remove');
        return checkRow({ ...c, kind: 'man editing', title: input, right: [c.right, remove] });
      }
      // a computed row: its value and why go under the title, the right cell says what it is (the mock-up's compact box)
      if (c.kind !== 'man' && c.kind !== 'rev') return checkRow({ ...c, sub: [c.right, c.sub].filter((x) => x && x !== '—').join(' — ') || null, right: el('span', { class: 'rb-computed' }, 'computed') });
      return checkRow(c);
    });
    if (typing.has(key)) {
      const input = el('input', { type: 'text', class: 'check-title-input', 'aria-label': `New manual check on ${owner}`, placeholder: 'What must a Maintainer confirm?', value: typing.get(key) });
      input.addEventListener('input', () => { typing.set(key, input.value); });
      const addIt = () => {
        const title = input.value.trim();
        if (!title) { errors.clear(); setErr(`gates:${key}`, 'a manual check needs a title'); draw(); return; }
        run([{ method: 'POST', path: `/api/work/goals/${enc(goalId)}/gates`, body: key === 'release' ? { kind: 'manual', title } : { kind: 'manual', stageId: key, title } }],
          `gates:${key}`, { ok: 'Check added.', after: () => typing.delete(key) });
      };
      input.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') { ev.preventDefault(); addIt(); }
        if (ev.key === 'Escape') { typing.delete(key); draw(); }
      });
      rows.push(el('div', { class: 'check man untick rb-typing' },
        el('span', { class: 'g', 'aria-hidden': 'true' }, '☐'),
        el('span', { class: 'grow' }, input),
        el('span', { class: 'r' },
          el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Add the check to ${owner}`, onclick: addIt }, 'Add'),
          el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Cancel the new check', onclick: () => { typing.delete(key); draw(); } }, '✕'))));
    }
    return rows;
  }
  const addCheckButton = (key, owner) => el('button', {
    class: 'btn btn-small', type: 'button', 'aria-label': `Add manual check to ${owner}`, disabled: !canWrite,
    title: canWrite ? 'POST /api/work/goals/:id/gates {kind: "manual"} — a row a Maintainer ticks' : 'Needs a Maintainer',
    onclick: () => {
      if (!typing.has(key)) typing.set(key, '');
      draw();
    },
  }, '+ check');

  // A stage's gate box: the header ABOVE (chevron toggle, "Gate", the strip, the live note, + check) and the
  // checks in the one box under it; the header is the only fold toggle. The fold is kept per browser and per stage, so a redraw
  // finds it again; a draft or a check being typed opens it. A lane's box starts folded, an ordered stage's open.
  function gateBox(s, draft) {
    const key = s.stage_id;
    const { green, total } = stageGateCounts(s);
    const cls = green === total ? 'green' : s.status === 'planned' ? 'locked' : 'red';
    const box = headedPanel({
      title: 'Gate',
      summary: gateStrip(s),
      actions: addCheckButton(key, s.title),
      expanded: !isLane(s),
      storageKey: `kaarne.releaseBuilder.gate.${key}.layout.v1`,
      box: false,
      className: 'rb-gate-panel',
      body: () => el('div', { class: `gate inset rb-gate ${cls}`, 'data-gate-box': key },
        el('div', { class: 'checks' }, gateRows({ key, rowsOf: () => stageChecks(s, tick()), owner: s.title, draft })),
        el('div', { class: 'gate-hint' }, draft ? 'rename or remove the manual checks (Save keeps the renames)' : 'live · recomputed after every save · computed rows cannot be removed'),
        errSlot(`gates:${key}`)),
    });
    if (draft || typing.has(key)) box.expand();
    return box.element;
  }

  // ---- stage cards ------------------------------------------------------------------------------------------
  function stageCard(s, board) {
    const lane = isLane(s);
    const m = board.members.get(s.stage_id) ?? { plans: [], tasks: [] };
    const block = canMove(s);
    const moveWhy = !canWrite ? 'Needs a Maintainer' : block.reason;
    const draft = drafts.get(s.stage_id) ?? null;
    const status = s.status === 'open' ? badge('warning', 'open') : s.status === 'passed' ? badge('good', 'passed') : null;

    const grip = handle(lane ? `drag up into the ordered row = it becomes stage ${nextOrdinal(goal)}` : 'drag left/right to reorder (the numbers follow); down into the lanes row makes it a lane', moveWhy);
    let title = el('span', { class: 'ttl' }, s.title);
    const acts = [];
    if (draft) {
      const input = el('input', { type: 'text', class: 'rb-title-input', 'aria-label': `Title of ${s.title}`, value: draft.title });
      input.addEventListener('input', () => { draft.title = input.value; });
      title = el('span', { class: 'ttl' }, input);
      acts.push(
        el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save ${s.title}`, onclick: () => saveDraft(s) }, 'Save'),
        el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel editing ${s.title}`, onclick: () => { drafts.delete(s.stage_id); draw(); } }, 'Cancel'));
    } else {
      acts.push(el('button', {
        class: 'rb-x', type: 'button', 'aria-label': `Edit ${s.title}`, disabled: !canWrite,
        title: canWrite ? 'rename the stage and its manual checks — PATCH /api/work/stages/:id {title}, PATCH /api/work/gates/:id {title}' : 'Needs a Maintainer',
        onclick: () => { drafts.set(s.stage_id, openDraft(s)); draw(); },
      }, '✎'));
    }

    const cards = [...m.plans.map((p) => boundRow('plan', p, 'stage')), ...m.tasks.map((t) => boundRow('task', t, 'stage'))];
    const empty = !m.plans.length && !m.tasks.length;
    const body = el('div', { class: 'rb-stg-b' },
      el('h4', {}, lane ? 'In this lane' : 'Plans', el('span', { class: 'n' }, `${m.plans.length} plan${m.plans.length === 1 ? '' : 's'}${m.tasks.length ? ` · ${m.tasks.length} task${m.tasks.length === 1 ? '' : 's'}` : ''} · drag in or out`)),
      cards.length ? el('div', { class: 'rb-cards' }, cards) : el('div', { class: 'rb-drop' }, lane ? 'empty lane — drop a plan here' : 'no plans — drop one here', el('span', { class: 'xs' }, s.status === 'planned' ? 'or remove it' : '')),
      gateBox(s, draft));

    const removable = s.status === 'planned' && empty;
    const foot = el('div', { class: 'rb-stg-f' },
      el('span', {}, `${s.landed ?? 0} landed`),
      el('span', { class: 'mono' }, String(s.stage_id).slice(0, 8)),
      el('span', { class: 'sp' }),
      removable ? el('button', {
        class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Remove ${lane ? 'lane' : 'stage'} ${s.title}`, disabled: !canWrite,
        title: canWrite ? 'DELETE /api/work/stages/:id — a planned stage with nothing bound (asks first)' : 'Needs a Maintainer',
        onclick: () => removeStage(s),
      }, lane ? 'Remove lane' : 'Remove') : null,
      el('a', { class: 'rb-link', href: `#/work/goals/${enc(goalId)}/stages`, title: 'the Stages page opens, passes and approves' }, 'Stages page ↗'));

    const node = el('div', {
      class: `rb-stg ${s.status === 'open' || s.status === 'passed' ? s.status : 'planned'}${lane ? ' lane' : ' rb-col'}${draft ? ' editing' : ''}`,
      'data-stage': s.stage_id, 'aria-label': `${lane ? 'lane' : `stage ${s.ordinal}`} ${s.title}`,
    },
    el('div', { class: 'rb-stg-h' }, grip, num(s), title, status, kindControl(s), acts),
    body, errSlot(`stage:${s.stage_id}`), foot);
    if (!moveWhy) draggable(grip, 'stage', s, node);
    dropNodes.set(s.stage_id, node);

    // plans / tasks bind here; a stage dragged over an ordered column lands before / after it; over a lane it becomes a lane
    target(node, (d) => {
      if (d.kind !== 'stage') return () => ({ to: s.stage_id, key: `stage:${s.stage_id}` });
      if (lane) return () => ({ to: 'lanes', key: `stage:${d.row.stage_id}` });
      return (ev) => {
        const r = node.getBoundingClientRect?.() ?? {};
        const after = (ev.clientX ?? 0) > (r.left ?? 0) + (r.width ?? 0) / 2;
        const ids = board.ordered.map((x) => x.stage_id);
        return { to: 'ordered', index: insertIndex(ids, d.row.stage_id, s.stage_id, after), key: `stage:${d.row.stage_id}`, cls: [after ? 'rb-ins-after' : 'rb-ins-before'] };
      };
    });
    return node;
  }

  async function saveDraft(s) {
    const draft = drafts.get(s.stage_id);
    if (!draft) return;
    const { writes, error } = draftWrites(s, draft);
    if (error) { errors.clear(); setErr(`stage:${s.stage_id}`, `Not saved: ${error}.`); draw(); return; }
    if (!writes.length) { drafts.delete(s.stage_id); draw(); return; }
    await run(writes, `stage:${s.stage_id}`, { ok: 'Stage saved.', after: () => drafts.delete(s.stage_id) });
  }

  async function removeStage(s) {
    const yes = await ask(removeStageQuestion(s));
    if (!yes) return;
    drafts.delete(s.stage_id);
    await run([{ method: 'DELETE', path: `/api/work/stages/${enc(s.stage_id)}` }], `stage:${s.stage_id}`, { ok: 'Stage removed.' });
  }

  // ---- the Add chooser ----------------------------------------------------------------------------------------
  function chooserCard() {
    const n = nextOrdinal(goal);
    const tile = (kind, numNode, head) => {
      const radio = el('input', { type: 'radio', name: 'rb-kind', value: kind, checked: chooser.kind === kind, 'aria-label': kind === 'ordered' ? `Ordered stage — gets number ${n}` : 'Lane — runs in parallel, no number' });
      radio.addEventListener('change', () => { chooser.kind = kind; draw(); });
      return el('label', { class: `rb-opt${chooser.kind === kind ? ' on' : ''}`, 'data-kind': kind },
        radio, numNode, el('b', {}, head), el('span', { class: 'e' }, kindSentence(kind, n)));
    };
    const title = el('input', { type: 'text', class: 'rb-inp', 'aria-label': 'Title of the new stage', placeholder: 'e.g. Install Arc', value: chooser.title });
    const create = el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Create', disabled: !canWrite || !chooser.title.trim(), onclick: () => doCreate() }, 'Create');
    title.addEventListener('input', () => { chooser.title = title.value; create.disabled = !canWrite || !title.value.trim(); });
    title.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') { ev.preventDefault(); doCreate(); } });
    async function doCreate() {
      const body = addBody(chooser.kind, chooser.title, goal);
      if (!body.title) { errors.clear(); setErr('add', 'a stage needs a title'); draw(); return; }
      await run([{ method: 'POST', path: `/api/work/goals/${enc(goalId)}/stages`, body }], 'add', {
        ok: chooser.kind === 'ordered' ? `Stage ${body.ordinal} added.` : 'Lane added.',
        after: () => { chooser.title = ''; },
      });
    }
    const node = el('div', { class: 'rb-chooser', 'data-chooser': '' },
      el('h3', {}, '+ Add to this release', el('span', { class: 'hint' }, 'first the kind, then a title')),
      el('div', { class: 'rb-kind', role: 'radiogroup', 'aria-label': 'Kind of the new stage' },
        tile('ordered', el('span', { class: 'rb-num ord' }, String(n)), `Ordered stage — gets number ${n} (the next free one)`),
        tile('lane', el('span', { class: 'rb-num lane' }, '∥'), 'Lane — runs in parallel, no number')),
      el('div', { class: 'rb-frow' }, el('span', { class: 'rb-lbl' }, 'Title'), title),
      el('div', { class: 'rb-frow' }, create,
        el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Cancel adding', onclick: () => { chooser.title = ''; chooser.kind = 'ordered'; draw(); } }, 'Cancel'),
        el('span', { class: 'xs muted' }, 'born planned · open it from the Stages page')),
      errSlot('add'));
    // a stage dropped on the chooser lands after the last ordered stage
    target(node, (d) => (d.kind === 'stage' ? () => ({ to: 'ordered', index: Number.MAX_SAFE_INTEGER, key: `stage:${d.row.stage_id}` }) : null));
    return node;
  }

  // ---- the release card ----------------------------------------------------------------------------------------
  function releaseCard(board) {
    const life = goal.lifecycle ?? (goal.status === 'current' ? 'open' : goal.status);
    const fieldInput = (field, label, tag = 'input') => {
      const value = field === 'title' ? goal.title : field === 'tag' ? goal.tag ?? '' : goal.summary ?? '';
      const node = el(tag, {
        class: 'rb-inp', 'aria-label': `Release ${label}`, disabled: !canWrite, title: canWrite ? `PATCH /api/work/goals/:id {${field}} — saved when you leave the field` : 'Needs a Maintainer',
        ...(tag === 'textarea' ? { rows: 2 } : { type: 'text' }), value,
      });
      node.addEventListener('change', () => {
        const { body, error } = fieldPatch(goal, field, node.value);
        if (error) { errors.clear(); setErr('release', `Not saved: ${error}.`); draw(); return; }
        if (!body) return;
        run([{ method: 'PATCH', path: `/api/work/goals/${enc(goalId)}`, body }], 'release', { ok: `Release ${label} saved.` });
      });
      // Enter saves a one-line field: leaving it fires the change (the DOM stand-in has no blur, so it fires it itself)
      if (tag !== 'textarea') node.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') { ev.preventDefault(); if (node.blur) node.blur(); else node.dispatchEvent(new Event('change')); } });
      return node;
    };
    const steps = ['planned', 'open', 'frozen', 'released'];
    const control = releaseLifecycleControl({
      goal, canWrite,
      onOpen: (w) => run([w], 'lifecycle', { ok: 'Release opened.' }),
      onBack: async (w) => {
        const yes = await ask({ title: 'Back to planned?', body: `${releaseName(goal)} goes back to planned: its stages cannot open until it is opened again.`, confirmLabel: 'Back to planned' });
        if (yes) await run([w], 'lifecycle', { ok: 'Release back to planned.' });
      },
    });
    const unbound = board.trayPlans.length;
    // The title, the version chip, the lifecycle badge, the id and the counts are the panel header's; the box
    // under it holds the fields only.
    const summary = el('span', { class: 'rb-rel-sum' },
      verChip(goal.tag, life), ' ', lifecycleBadge(life), ' ', el('span', { class: 'xs muted mono' }, String(goal.goal_id).slice(0, 8)), ' ',
      el('span', { class: 'xs muted' }, `${board.planTotal} plan${board.planTotal === 1 ? '' : 's'} · ${board.ordered.length} ordered stage${board.ordered.length === 1 ? '' : 's'} · ${board.lanes.length} lane${board.lanes.length === 1 ? '' : 's'} · ${unbound} plan${unbound === 1 ? '' : 's'} with no stage · ${board.looseTotal} loose task${board.looseTotal === 1 ? '' : 's'} (${board.looseDone} done)`));
    const body = el('div', { class: 'rb-rel', 'data-release': goal.goal_id },
      el('div', { class: 'rb-rel-grid' },
        el('label', { class: 'rb-frow' }, el('span', { class: 'rb-lbl' }, 'Title'), fieldInput('title', 'title')),
        el('label', { class: 'rb-frow' }, el('span', { class: 'rb-lbl' }, 'Tag'), fieldInput('tag', 'tag')),
        el('div', { class: 'rb-frow' }, el('span', { class: 'rb-lbl' }, 'Lifecycle'),
          el('span', { class: 'rb-seg ro', role: 'img', 'aria-label': `lifecycle ${life}` }, steps.map((w) => el('span', { class: w === life ? 'on' : '' }, w))),
          control),
        el('label', { class: 'rb-frow wide' }, el('span', { class: 'rb-lbl' }, 'Summary'), fieldInput('summary', 'summary', 'textarea'))),
      errSlot('lifecycle'), errSlot('release'),
      el('div', { class: 'xs muted' }, 'Open release is the one lifecycle move here; Freeze, Unfreeze and Release stay on the release page. Stages open and pass on the Stages page.'));
    return { summary, body };
  }

  // ---- the trays ---------------------------------------------------------------------------------------------
  function noStageTray(board) {
    const body = el('div', { class: 'rb-tray', 'data-tray': 'no-stage' },
      board.trayPlans.length || board.trayTasks.length
        ? el('div', { class: 'rb-cards' }, board.trayPlans.map((p) => boundRow('plan', p, 'tray')), board.trayTasks.map((t) => boundRow('task', t, 'tray')))
        : el('p', { class: 'muted small' }, 'Nothing here — every plan and open loose task of this release sits in a stage.'),
      board.trayDone.length ? el('details', { class: 'rb-done' },
        el('summary', {}, `▸ ${board.trayDone.length} done loose task${board.trayDone.length === 1 ? '' : 's'}`),
        el('div', { class: 'rb-cards' }, board.trayDone.map((t) => boundRow('task', t, 'tray')))) : null,
      errSlot('tray'));
    target(body, (d) => (d.kind === 'stage' ? null : () => ({ to: 'tray', key: 'tray' })));
    dropNodes.set('tray', body);
    const summary = el('span', { class: 'hint', 'data-tray-count': '' }, `${board.trayPlans.length} plan${board.trayPlans.length === 1 ? '' : 's'} · ${board.trayTasks.length} open loose task${board.trayTasks.length === 1 ? '' : 's'} · ${board.trayDone.length} done (folded)`);
    return {
      summary,
      body: el('div', { class: 'rb-sect-body' },
        el('div', { class: 'xs muted' }, 'These count for the release gate only. Drag each onto a stage or a lane, or use Bind to…; drag a card back here to take it out of its stage.'),
        body),
    };
  }

  // One row's Bind to…, the no-drag twin of its drag. A plan is on the page twice (the tray or its stage card, and All plans),
  // so each surface has its own open key and its own refusal slot. A stage card sits in .rb-cols, whose overflow would clip
  // a floating menu: there the button is the short one and the menu takes its place in the flow, under the row.
  function bindMenu(kind, row, where = 'all') {
    const id = `${kind}:${row.plan_id ?? row.task_id}`;
    const key = where === 'all' ? id : `${where}:${id}`;
    const open = bindOpen === key;
    const inFlow = where === 'stage';
    const btn = el('button', {
      class: 'btn btn-small', type: 'button', 'aria-haspopup': 'menu', 'aria-expanded': open ? 'true' : 'false',
      'aria-label': `Bind ${row.title} to…`, disabled: !canWrite, title: canWrite ? (inFlow ? 'move it to another stage or lane, or to no stage' : 'pick a stage or a lane of this release') : 'Needs a Maintainer',
      onclick: () => { bindOpen = open ? null : key; draw(); },
    }, inFlow ? '⋯' : 'Bind to…');
    const menu = open ? el('div', { class: 'rb-menu', role: 'menu', 'aria-label': `Bind ${row.title} to` },
      rowBindTargets(goal, kind, row).map((t) => el('button', {
        type: 'button', role: 'menuitem', 'data-bind': t.stageId,
        onclick: () => bind(kind, row, t.stageId, { key: `row:${key}` }),
      }, t.label))) : null;
    if (menu && inFlow) { menu.style.position = 'static'; menu.style.minWidth = '0'; }
    return { open, control: el('span', { class: 'rb-bind' }, btn, inFlow ? null : menu), below: inFlow ? menu : null, errKey: `row:${key}` };
  }

  // A row of the in-no-stage tray or a stage card: the card with its Bind to…, and the store's refusal under it.
  function boundRow(kind, row, where) {
    const { control, below, errKey } = bindMenu(kind, row, where);
    return [kind === 'plan' ? planCard(row, { extra: control }) : taskCard(row, { extra: control }), below, errSlot(errKey)];
  }

  function trayRows(list) {
    const groups = allPlans({ plans, tasks: loose, goals, goal, query: tray.query });
    if (!groups.length) return [el('p', { class: 'muted small' }, tray.query ? `Nothing matches “${tray.query}”.` : 'No draft or active plan, and no open loose task, in this workspace.')];
    return groups.map((g) => {
      const name = g.group ? (goals.find((x) => x.goal_id === g.group.goal_id)?.tag ? `${g.group.title} (${goals.find((x) => x.goal_id === g.group.goal_id).tag})` : g.group.title) : 'No release';
      const isThis = g.group?.goal_id === goal.goal_id;
      const where = (row) => (row.here ? `here · ${row.stageTitle ?? 'no stage'}` : null);
      const keyOf = (kind, row) => `row:${kind}:${row.plan_id ?? row.task_id}`;
      // .rb-here's opacity makes a stacking context: inside it the open menu is dimmed and painted under the rows after it, so
      // a click on an item lands on the next row and nothing is sent. The row with the open menu is not dimmed.
      const allRow = (kind, row) => {
        const { open, control } = bindMenu(kind, row);
        const node = kind === 'plan'
          ? planCard(row, { here: where(row), showStatus: true, extra: control })
          : taskCard(row, { here: where(row), extra: control });
        if (open) node.style.opacity = '1';
        return [node, errSlot(keyOf(kind, row))];
      };
      return el('div', { class: 'rb-group', 'data-group': g.group?.goal_id ?? 'none' },
        el('h4', {}, name, isThis ? el('span', { class: 'n' }, 'this release') : null),
        g.plans.length ? el('div', { class: 'rb-cards' }, g.plans.map((p) => allRow('plan', p))) : null,
        g.tasks.length ? [el('h5', {}, 'Loose tasks'), el('div', { class: 'rb-cards' }, g.tasks.map((t) => allRow('task', t)))] : null);
    }).concat(list ?? []);
  }

  function allPlansTray() {
    const list = el('div', { class: 'rb-all-list' }, trayRows());
    const search = el('input', { type: 'search', class: 'rb-inp', 'aria-label': 'Search plans and loose tasks', placeholder: 'Search by number or title — e.g. 87', value: tray.query });
    search.addEventListener('input', () => { tray.query = search.value; bindOpen = null; replace(list, trayRows()); });
    return {
      summary: el('span', { class: 'hint' }, 'every draft or active plan of the workspace, and its loose tasks'),
      body: el('div', { class: 'rb-all' },
        el('div', { class: 'xs muted' }, 'Drag a row onto any stage or lane, or use Bind to…; a plan of another release asks first. Rows already in this release are dimmed with their stage.'),
        el('div', { class: 'rb-tray rb-all-body' }, search, list)),
    };
  }

  // ---- release-level gates ------------------------------------------------------------------------------------
  function releaseGates() {
    const draft = drafts.get('release') ?? null;
    const rolled = goal.stagePassed ?? [];
    const passedAll = rolled.length > 0 && rolled.every((r) => r.state === 'green');
    const stagesRow = { gateId: null, kind: 'stages_passed', title: 'Every stage passed', state: passedAll ? 'green' : rolled.length ? 'red' : 'unknown', detail: `${rolled.filter((r) => r.state === 'green').length} / ${rolled.length} stages passed` };
    const approved = (goal.reviews ?? []).some((r) => r.subjectKind === 'goal' && r.verdict === 'approve');
    const pseudo = { gates: [...(goal.gates ?? []), stagesRow], review: { approved } };
    const rowsOf = () => [
      ...(goal.gates ?? []).map((g) => gateCheck(g, tick())), gateCheck(stagesRow),
      { state: 'rev', kind: 'rev', glyphKey: 'rev', title: 'Release approved', right: approved ? 'approved' : 'not yet', sub: 'the human review that releases it — on the release page, not here' },
    ];
    const save = async () => {
      const { writes } = draftWrites({ stage_id: '-', title: goal.title, body: '', gates: goal.gates ?? [] }, { title: goal.title, body: '', gates: draft.gates });
      if (!writes.length) { drafts.delete('release'); draw(); return; }
      await run(writes, 'gates:release', { ok: 'Checks saved.', after: () => drafts.delete('release') });
    };
    const manual = (goal.gates ?? []).some((g) => g.kind === 'manual');
    // The header holds the strip, the hint and the buttons (+ check, Edit checks, or Save / Cancel); the box
    // under it holds the checks only.
    const actions = el('span', { class: 'rb-relgates-acts' },
      addCheckButton('release', 'the release'),
      draft
        ? [el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Save the release checks', onclick: save }, 'Save'),
          el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Cancel editing the release checks', onclick: () => { drafts.delete('release'); draw(); } }, 'Cancel')]
        : el('button', {
            class: 'btn btn-small', type: 'button', 'aria-label': 'Edit the release checks', disabled: !canWrite || !manual,
            title: !canWrite ? 'Needs a Maintainer' : manual ? 'rename or remove the manual checks' : 'no manual check yet — add one first',
            onclick: () => { drafts.set('release', openDraft({ title: goal.title, body: '', gates: goal.gates ?? [] })); draw(); },
          }, '✎ Edit checks'));
    return {
      summary: el('span', { class: 'rb-gate-sum' }, gateStrip(pseudo),
        el('span', { class: 'hint' }, 'what must be green before "Release" — on top of every stage passing'),
        el('span', { class: 'n' }, 'live · recomputed after every save')),
      actions,
      body: el('div', { class: 'rb-relgates', 'aria-label': 'Release-level gates', 'data-gate-box': 'release' },
        el('div', { class: 'checks inset' }, gateRows({ key: 'release', rowsOf, owner: 'the release', draft })),
        el('div', { class: 'xs muted' }, manual ? 'computed rows cannot be removed' : 'the release has no manual check yet'),
        errSlot('gates:release')),
    };
  }

  // ---- the AI rail ("Think it through") -----------------------------------------------------------------------
  // Every Apply below ends in applyWrite(): ONE write, through run() — the same send-then-refresh path as a drag.
  async function applyWrite(write, { key, ok, question = null }) {
    if (!write || busy) return;
    if (question) {
      const yes = await ask(question);
      if (!yes) return;
    }
    await run([write], key, { ok });
  }

  const cardKey = (c) => `${goalId}|${c.id}`;
  const dismissBtn = (c) => el('button', {
    class: 'btn btn-small ghost', type: 'button', 'aria-label': `Dismiss: ${c.title}`, title: 'hide this card until the page is reloaded',
    onclick: () => { dismissed.add(cardKey(c)); paintRail(); },
  }, 'Dismiss');
  const applyBtn = (label, name, onclick, disabled = '', primary = true) => el('button', {
    class: `btn btn-small${primary ? ' btn-primary' : ''}`, type: 'button', 'aria-label': name, disabled: Boolean(disabled), title: disabled || name, onclick,
  }, label);
  const aiCard = (c, tone, ...kids) => el('div', { class: `rb-aic${tone ? ` ${tone}` : ''}`, 'data-card': c.id, 'data-kind': c.kind },
    el('div', { class: 't' }, el('span', { class: 'k' }, c.label), el('span', {}, c.title)), ...kids);

  // A card from the computed checks (releaseSuggestions.checkCards): Apply sends the check's own write.
  function checkCardNode(c) {
    const key = `rail:${c.id}`;
    const why = !canWrite ? 'Needs a Maintainer' : c.blocked;
    let value = rail.pick.get(c.id) ?? '';
    let control = null;
    let apply = null;
    const refresh = () => { if (apply) apply.disabled = Boolean(why) || Boolean(c.input && !String(value).trim()); };
    if (c.input === 'stage') {
      control = el('select', { class: 'rb-inp', 'aria-label': `Stage for ${c.subject.title}` },
        el('option', { value: '' }, 'pick a stage…'),
        bindTargets(goal).map((t) => el('option', { value: t.stageId, selected: t.stageId === value }, t.label)));
      control.addEventListener('change', () => { value = control.value; rail.pick.set(c.id, value); refresh(); });
    } else if (c.input === 'title') {
      control = el('input', { type: 'text', class: 'rb-inp', 'aria-label': `New manual check for ${c.subject.title}`, placeholder: 'What must a Maintainer confirm?', value });
      control.addEventListener('input', () => { value = control.value; rail.pick.set(c.id, value); refresh(); });
    }
    const verb = c.kind === 'release-planned' ? 'Open release' : c.kind === 'empty-stage' ? 'Remove stage' : c.kind === 'ordinal-gap' ? 'Renumber' : c.input === 'title' ? 'Add check' : 'Apply';
    apply = applyBtn(verb, `Apply: ${c.title}`, () => applyWrite(c.write(value), { key, ok: c.ok, question: c.ask }), why, c.kind !== 'empty-stage');
    if (c.kind === 'empty-stage') apply.classList.add('btn-danger');
    refresh();
    return aiCard(c, c.kind === 'release-planned' || c.kind === 'ordinal-gap' ? 'info' : 'warn',
      el('div', { class: 'why' }, c.why), control, errSlot(key), el('div', { class: 'acts' }, apply, dismissBtn(c)));
  }

  // The order card: the proposed ladder; ONE Apply sends the next write of it (orderStep), the card re-derives after the refresh.
  function orderCardNode(c) {
    const step = orderStep(goal, c.lines);
    const key = `rail:${c.id}`;
    const why = !canWrite ? 'Needs a Maintainer' : step.blocked || (step.write ? '' : 'nothing left to apply');
    const label = step.remaining > 1 ? `Apply next step (${step.remaining} left)` : 'Apply order';
    return aiCard(c, '',
      el('div', { class: 'prop' }, c.lines.map((l) => el('div', { class: 'ln', 'data-line': l.stageId },
        el('span', { class: `rb-num ${l.to == null ? 'lane' : 'ord'} sm` }, l.to == null ? '∥' : String(l.to)),
        el('span', { class: 'w' }, l.stageTitle),
        el('span', { class: 'xs muted' }, `${l.from == null ? 'lane' : `№ ${l.from}`} → ${l.to == null ? 'lane' : `№ ${l.to}`}`)))),
      c.dropped.length ? el('div', { class: 'flags xs' }, c.dropped.map((d) => el('div', {}, `⚑ ${d}`))) : null,
      step.remaining > 1 ? el('div', { class: 'xs muted' }, 'one write per click — the card shows what is left after each') : null,
      errSlot(key),
      el('div', { class: 'acts' }, applyBtn(label, `Apply: ${c.title}`, () => applyWrite(step.write, { key, ok: 'Order applied.' }), why), dismissBtn(c)));
  }

  // The unbound and gates cards: each line has its own Apply (one write each); a line already in place reads done.
  function linesCardNode(c) {
    const key = `rail:${c.id}`;
    const rows = c.lines.map((l, i) => {
      const what = c.kind === 'unbound' ? `${l.kind} ${l.title}` : l.title;
      const where = c.kind === 'unbound' ? l.stageTitle : l.stageTitle ?? 'the release';
      const why = !canWrite ? 'Needs a Maintainer' : l.done ? 'already in place' : l.write ? '' : 'nothing to write';
      return el('div', { class: `ln${l.done ? ' done' : ''}`, 'data-line': i },
        el('span', { class: 'w' }, what),
        el('span', { class: 'xs muted' }, `→ ${where}`),
        l.done ? el('span', { class: 'xs muted' }, '✓ in place')
          : applyBtn('Apply', `Apply: ${what} → ${where}`, () => applyWrite(l.write, { key: `${key}:${i}`, ok: c.kind === 'unbound' ? 'Bound.' : 'Check added.' }), why),
        errSlot(`${key}:${i}`));
    });
    return aiCard(c, c.kind === 'gates' ? 'info' : 'warn',
      el('div', { class: 'prop' }, rows),
      c.dropped.length ? el('div', { class: 'flags xs' }, c.dropped.map((d) => el('div', {}, `⚑ ${d}`))) : null,
      el('div', { class: 'acts' }, dismissBtn(c)));
  }

  // The draft card: 'Use draft' leaves the text for the release page's note editor, UNSAVED; Save there is the only PATCH.
  function noteCardNode(c) {
    return aiCard(c, '',
      el('pre', { class: 'rb-aic-pre' }, c.markdown),
      el('div', { class: 'acts' },
        applyBtn('Use draft', 'Use draft: open the release note editor with this text, unsaved', () => {
          stashNoteDraft(goalId, c.markdown);
          ctx.navigate(`#/work/goals/${enc(goalId)}`);
        }, canWrite ? '' : 'Needs a Maintainer'),
        dismissBtn(c)));
  }

  function unreadableNode(c) {
    return aiCard(c, 'crit', el('div', { class: 'why' }, c.why), el('div', { class: 'acts' }, dismissBtn(c)));
  }

  function answerCards() {
    if (!rail.answer) return [];
    const { cards } = parseSuggestions(rail.answer, { goal, plans, tasks: loose });
    return cards.filter((c) => !dismissed.has(cardKey(c))).map((c) => {
      if (c.kind === 'unreadable') return unreadableNode(c);
      if (c.kind === 'order') return orderStep(goal, c.lines).remaining === 0 && !c.dropped.length ? null : orderCardNode(c);
      if (c.kind === 'note') return noteCardNode(c);
      return c.lines.length && c.lines.every((l) => l.done) && !c.dropped.length ? null : linesCardNode(c);
    }).filter(Boolean);
  }

  function composer() {
    const memberPlans = plans.filter((p) => p.goal_id === goalId && LIVE_PLAN(p)).length;
    const looseHere = loose.filter((t) => !t.plan_id && taskGoal(t) === goalId && OPEN_TASK(t)).length;
    const text = el('textarea', { class: 'rb-inp', rows: 2, 'aria-label': 'Ask about this release', placeholder: 'Ask about this release… e.g. "which lane should be a stage?"' });
    text.value = rail.question;
    text.addEventListener('input', () => { rail.question = text.value; });
    const open = el('button', {
      class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Open in Ask AI', disabled: rail.busyAsk,
      title: 'opens the right-rail thread with the release as context and the question prefilled — nothing is sent until you press Send there',
      onclick: () => askThread(),
    }, 'Open in Ask AI');
    return el('div', { class: 'rb-compose' },
      el('div', { class: 'ctx' },
        el('span', { class: 'rb-chip mono', title: 'the mention the thread opens with' }, `goal ${String(goalId).slice(0, 8)}`),
        el('span', { class: 'rb-chip' }, `${(goal.stages ?? []).length} stages · ${memberPlans} plans`),
        el('span', { class: 'rb-chip' }, `${looseHere} loose tasks`)),
      text,
      el('div', { class: 'rb-frow' }, open, el('span', { class: 'xs muted' }, 'opens the right-rail thread with the release as context')));
  }

  async function askThread() {
    if (rail.busyAsk) return;
    rail.busyAsk = true;
    replace(railMsg);
    const prompt = releaseBuilderPrompt({ goal, stages: goal.stages, plans, tasks: loose, checks: modelChecks(goal, plans, loose), question: rail.question });
    try {
      const session = await chat.askAI({ workspace: goal.workspace_id, kind: 'work', id: goalId, title: goal.title }, railMsg, { prompt });
      rail.asked = session?.sessionId ?? null;
      rail.answer = null;
    } finally {
      rail.busyAsk = false;
    }
    if (!destroyed) paintRail();
  }

  // Take the thread's last answer. The listener calls this when a turn of the thread ends; the button is the manual twin.
  async function readAnswer() {
    if (!rail.asked) return;
    let a = null;
    try {
      a = await chat.lastAssistantAnswer(rail.asked);
    } catch (e) {
      if (!destroyed) replace(railMsg, errorNotice(e));
      return;
    }
    if (destroyed) return;
    replace(railMsg);
    if (!a) replace(railMsg, notice('info', 'The thread has not answered yet.'));
    else { rail.answer = a.text; rail.complete = a.complete; }
    paintRail();
  }

  function paintRail() {
    if (!rail.node) return;
    const checkList = checkCards(goal, plans, loose).filter((c) => !dismissed.has(cardKey(c)));
    const answer = answerCards();
    replace(rail.node,
      el('div', { class: 'rb-ai-h' }, el('span', { class: 'ico', 'aria-hidden': 'true' }, '✦'), el('b', {}, 'Think it through'), el('span', { class: 'xs muted' }, '· Ask AI')),
      el('div', { class: 'xs muted' }, 'Read-only until you click. Every Apply sends the one write its card names, through the same path as a drag — the model never writes.'),
      el('div', { class: 'rb-ai-cards', 'data-rail': 'cards' },
        answer.length ? el('div', { class: 'rb-ai-sub', 'data-rail': 'answer' }, 'From the thread') : null, answer,
        el('div', { class: 'rb-ai-sub', 'data-rail': 'checks' }, `Checks · ${checkList.length}`),
        checkList.length ? checkList.map(checkCardNode) : el('p', { class: 'xs muted' }, 'Nothing open — every plan sits in a stage, no stage is empty, the numbers follow, every gate has a manual check.')),
      rail.asked ? el('div', { class: 'rb-frow' },
        el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Read the thread’s answer', title: 'turn the last answer’s kaarne-suggestions block into cards', onclick: () => readAnswer() }, 'Read the answer'),
        el('span', { class: 'xs muted' }, rail.answer && !rail.complete ? 'the thread is still answering' : 'cards appear here when the thread answers')) : null,
      composer(),
      railMsg,
      el('div', { class: 'xs muted' }, 'Checks are computed here, no model. Order, binds, gates and the note come from the thread — the model answers in a fenced block the rail turns into cards.'));
  }

  // ---- assembly -------------------------------------------------------------------------------------------------
  function draw() {
    dropNodes.clear();
    const board = boardOf(goal, plans, loose);
    const life = goal.lifecycle ?? (goal.status === 'current' ? 'open' : goal.status);
    const header = pageHeader(ctx, {
      title: ['Release builder', verChip(goal.tag, life)],
      sub: 'set the release up, then open it — stages open and pass on the Stages page',
    });

    const slot = el('div', { class: 'rb-drop rb-slot', 'data-slot': '0', title: 'drop a stage here = it becomes stage 1, the others follow' },
      el('span', { class: 'rb-num ghost' }, '1'), board.lanes.length ? 'drop a lane here to make it stage 1' : 'drop a stage here to make it stage 1');
    target(slot, (d) => (d.kind === 'stage' ? () => ({ to: 'ordered', index: 0, key: `stage:${d.row.stage_id}` }) : null));
    const cols = el('div', { class: 'rb-cols', 'data-row': 'ordered' }, slot, board.ordered.map((s) => stageCard(s, board)), chooserCard());
    target(cols, (d) => (d.kind === 'stage' ? () => ({ to: 'ordered', index: Number.MAX_SAFE_INTEGER, key: `stage:${d.row.stage_id}` }) : null));

    const orderedBody = el('div', { class: 'rb-sect-body' },
      el('div', { class: 'xs muted' }, 'Drag a stage to reorder — the numbers renumber 1…n. Drag a lane up here to give it a number; drag a stage down to make it a lane.'),
      cols);

    const lanesGrid = el('div', { class: 'rb-lanes', 'data-row': 'lanes' },
      board.lanes.length ? board.lanes.map((s) => stageCard(s, board)) : el('div', { class: 'rb-drop' }, 'no lanes — drag a stage down here to make it a lane'));
    // The whole lanes body takes a dropped stage (it carried data-lanes when the section was the drop target).
    const lanesBody = el('div', { class: 'rb-sect-body', 'data-lanes': '' },
      el('div', { class: 'xs muted' }, `${board.lanes.length} lane${board.lanes.length === 1 ? '' : 's'}. A lane still has a gate and must pass before "Release", but no stage waits for it.`),
      lanesGrid);
    target(lanesBody, (d) => (d.kind === 'stage' ? () => ({ to: 'lanes', key: `stage:${d.row.stage_id}` }) : null));

    const ai = el('aside', { class: 'rb-ai', 'aria-label': 'Think it through — Ask AI' });
    rail.node = ai;
    paintRail();

    // The page is panelPage's: six panels, each a header bar above its body, folded from the header only. The panels are noHide
    // (a builder with a hidden drop target is no builder), so the page has no toolbar of toggles.
    const rel = releaseCard(board);
    const nostage = noStageTray(board);
    const allp = allPlansTray();
    const relg = releaseGates();
    const bodyOf = (node) => ({ mount(slot) { slot.append(node); return null; } });
    const title = (num, cls, text) => el('span', { class: 'rb-panel-title' }, el('span', { class: `rb-num ${cls} sm` }, num), ` ${text}`);
    pagePanels?.destroy();
    pagePanels = panelPage({
      key: 'releaseBuilder', v2: true,
      narrowBelow: 0, // never the accordion: a drag crosses panels (a plan from All plans onto a stage), so they must be open together
      panels: [
        { id: 'release', title: 'Release', noHide: true, keepMounted: true, ...bodyOf(rel.body) },
        { id: 'ordered', title: title('№', 'ord', 'Ordered stages'), noHide: true, keepMounted: true, ...bodyOf(orderedBody) },
        { id: 'lanes', title: title('∥', 'lane', 'Lanes — in parallel'), noHide: true, keepMounted: true, ...bodyOf(lanesBody) },
        { id: 'nostage', title: '⚑ In this release, in no stage', noHide: true, keepMounted: true, ...bodyOf(nostage.body) },
        { id: 'allplans', title: 'All plans', noHide: true, keepMounted: true, ...bodyOf(allp.body) },
        { id: 'relgates', title: 'Release-level gates', noHide: true, keepMounted: true, actions: relg.actions, ...bodyOf(relg.body) },
      ],
    });
    pagePanels.setSummary('release', rel.summary);
    pagePanels.setSummary('ordered', el('span', { class: 'hint' }, 'left → right, one after another · one open at a time'));
    pagePanels.setSummary('lanes', el('span', { class: 'hint' }, 'beside the ordered stages · no number · block nothing'));
    pagePanels.setSummary('nostage', nostage.summary);
    pagePanels.setSummary('allplans', allp.summary);
    pagePanels.setSummary('relgates', relg.summary);
    pagePanels.element.classList.add('rb-panels');
    const main = el('div', { class: 'rb-main' }, pagePanels.element);

    const actions = el('div', { class: 'rel-actions' },
      el('a', { class: 'btn btn-small', href: `#/work/goals/${enc(goalId)}`, title: 'the release page: Freeze, Release, approvals, the note' }, 'Release page ↗'),
      el('a', { class: 'btn btn-small', href: `#/work/goals/${enc(goalId)}/stages`, title: 'the Stages page: open, pass, reopen, approve' }, 'Stages page ↗'));

    const next = el('div', { class: `rb-page ${CARDS_V2_CLASSES}`, 'data-goal': goal.goal_id },
      header, actions, el('div', { class: 'rb' }, main, ai),
      el('div', { class: 'rel-foot' },
        el('span', {}, 'every change is saved as you make it — one write each; a refusal shows under the card it answers'),
        el('span', {}, 'a planned stage reads dashed · an open or passed stage keeps its kind and number')));
    replace(container, next);
  }

  draw();
  return () => { destroyed = true; stopListening?.(); pagePanels?.destroy(); pagePanels = null; };
}
