// SPDX-License-Identifier: AGPL-3.0-or-later
// A task's own stage, from the dashboard. The store already lets one task sit in a different
// stage than its plan (task.stage_id overrides the plan's stage_id; work(action="update", id=<task>, stage=<stageId>)); this file is the
// control for it and the list that shows it.
//
//   taskStageChoices(task, plan, goalById)  pure: what the picker offers for one task — the goal it resolves to, that goal's stages,
//                                            the stage it inherits from its plan and the override it carries.
//   taskStagePayload(value)                 pure: the PATCH body — { stage_id: "<id>" } binds, { stage_id: null } goes back to inheriting.
//   taskStagePicker(task, c)                the control on a task card: a select ("inherit plan stage" first, then the goal's stages), the
//                                            override as a chip, the store's refusal inline. Admins only; anyone else sees the chip.
//   stageBoundTasks(stage, tasks, plans)    pure: the tasks bound DIRECTLY to a stage, grouped under their plan (the Stages page).
//   boundTasksBlock(stage, tasks, plans)    the block the Stages page draws from it, each task wearing an "override" marker.
//
// The write is the one the task card already makes for the preferred variant: c.patch(body) is the page's
// actions.patchTask (PATCH /api/work/tasks/:id, then the page reads its rows again). A refusal (the store checks the stage against the
// task's resolved goal) comes back as the thrown error and is said in the control's own slot, not in a modal.

import { el, replace, notice, badge } from '../dom.js';
import { friendlyMessage } from '../api.js';

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));

export const INHERIT = '';

// The goal a task counts for: its own override, else its plan's (the server's resolved_goal_id says the same).
export function taskGoalId(task, plan) {
  return str(task?.resolved_goal_id) || str(task?.goal_id) || str(plan?.goal_id) || '';
}

// { goal, stages, inherited, override, ownStageId, canPick, why }
//   goal       the goal row the task resolves to (null: none, or its row did not load)
//   stages     that goal's stages, in the goal's own order
//   inherited  the stage the plan puts the task in (null: none) — what "inherit plan stage" means for this task
//   override   the stage row this task is bound to itself (null: it inherits); a stage id the goal no longer lists comes back as { stage_id }
//   canPick    false when there is nothing to pick from (no release for the task, or its stages did not load); `why` says so
export function taskStageChoices(task, plan, goalById) {
  const goalId = taskGoalId(task, plan);
  const goal = goalId ? goalById?.get?.(goalId) ?? null : null;
  const stages = Array.isArray(goal?.stages) ? goal.stages : [];
  const byId = new Map(stages.map((s) => [s.stage_id, s]));
  const ownStageId = str(task?.stage_id);
  const planStageId = str(plan?.stage_id);
  const inherited = planStageId && byId.has(planStageId) ? byId.get(planStageId) : null;
  const override = ownStageId ? byId.get(ownStageId) ?? { stage_id: ownStageId, title: ownStageId, status: '' } : null;
  let why = '';
  if (!goalId) why = 'This task is in no release yet — bind it (or its plan) to a release first.';
  else if (!goal) why = 'The release of this task did not load.';
  else if (!stages.length) why = 'The release has no stages yet.';
  return { goalId, goal, stages, inherited, override, ownStageId, canPick: !why, why };
}

// The PATCH body for a pick: '' (inherit) unbinds the task's own stage, anything else binds it.
export const taskStagePayload = (value) => ({ stage_id: str(value) || null });

const stageName = (s) => (s?.title ? str(s.title) : str(s?.stage_id));
const optionText = (s) => `${s.ordinal != null ? `${s.ordinal}. ` : ''}${stageName(s)}${s.status && s.status !== 'open' ? ` — ${s.status}` : ''}`;

// The word beside the select for a task that carries its own stage.
export const OVERRIDE_WORD = 'override';

// c: { plan, goalById, isAdmin, patch(body) -> promise (rejects with the store's refusal) }. Returns the node, or null when there is
// nothing to say (a non-admin on a task that carries no override).
export function taskStagePicker(task, c = {}) {
  const ch = taskStageChoices(task, c.plan, c.goalById);
  const chip = ch.override
    ? el('span', { class: 'chip chip-stage tsp-chip', 'data-override': '', title: `This task's own stage (it overrides the plan's): ${stageName(ch.override)}` },
        stageName(ch.override), ' ', el('span', { class: 'tsp-ovr' }, OVERRIDE_WORD))
    : null;
  if (!c.isAdmin) return chip ? el('div', { class: 'tsp' }, el('span', { class: 'tsp-lbl' }, 'Stage'), chip) : null;

  const slot = el('div', { class: 'tsp-err', role: 'status' });
  const inheritText = task?.plan_id
    ? `inherit plan stage (${ch.inherited ? stageName(ch.inherited) : 'none'})`
    : 'no stage';
  const options = [el('option', { value: INHERIT }, inheritText)];
  for (const s of ch.stages) options.push(el('option', { value: s.stage_id }, optionText(s)));
  // a stage id the goal does not list any more stays selectable as what it is, so the select shows the truth
  if (ch.override && !ch.stages.some((s) => s.stage_id === ch.ownStageId)) options.push(el('option', { value: ch.ownStageId }, `${ch.ownStageId} (not in this release)`));
  const label = `Stage of ${str(task?.title)}`;
  const sel = el('select', {
    class: 'tsp-select', 'aria-label': label, disabled: ch.canPick ? null : true, title: ch.canPick ? 'Bind this task to a stage of its release' : ch.why,
  }, options);
  sel.value = ch.ownStageId;

  let busy = false;
  sel.addEventListener('change', async () => {
    if (busy) return;
    const next = sel.value;
    if (next === ch.ownStageId) return;
    busy = true;
    sel.disabled = true;
    replace(slot);
    try {
      await c.patch(taskStagePayload(next));
      // success: the page reads its rows again and draws this card afresh from them
    } catch (e) {
      sel.value = ch.ownStageId;
      replace(slot, notice('critical', friendlyMessage(e)));
    } finally {
      busy = false;
      sel.disabled = !ch.canPick;
    }
  });
  // a click on the select is never a click on anything behind it
  sel.addEventListener('click', (e) => e.stopPropagation?.());
  return el('div', { class: 'tsp', 'data-stage-picker': task?.task_id ?? '' },
    el('label', { class: 'tsp-lbl' }, 'Stage', sel),
    chip,
    ch.canPick ? null : el('span', { class: 'muted small tsp-why' }, ch.why),
    slot);
}

// ---- the Stages page -----------------------------------------------------------------------------------------------------------
// Every task whose OWN stage_id is this stage, grouped under its plan (a task with no plan: one "No plan" group last). A task that is
// only in the stage through its plan is not listed here: the plan row shows it already. Groups keep the plans feed's order; a plan the
// feed does not carry is named by its id.
export function stageBoundTasks(stage, tasks, plans) {
  const planById = new Map((Array.isArray(plans) ? plans : []).map((p) => [p.plan_id, p]));
  const groups = new Map();
  for (const t of Array.isArray(tasks) ? tasks : []) {
    if (!t || str(t.stage_id) !== str(stage?.stage_id) || !t.stage_id) continue;
    const key = str(t.plan_id);
    if (!groups.has(key)) groups.set(key, { planId: key || null, planTitle: key ? str(planById.get(key)?.title) || key : 'No plan', tasks: [] });
    groups.get(key).tasks.push(t);
  }
  const out = [...groups.values()];
  for (const g of out) g.tasks.sort((a, b) => (a.ordinal ?? 1e9) - (b.ordinal ?? 1e9));
  return out.sort((a, b) => (a.planId ? 0 : 1) - (b.planId ? 0 : 1));
}

const TASK_TONE = { done: 'good', cancelled: 'neutral', deferred: 'neutral', blocked: 'warning', in_progress: 'warning' };

export function boundTasksBlock(stage, tasks, plans) {
  const groups = stageBoundTasks(stage, tasks, plans);
  if (!groups.length) return null;
  const n = groups.reduce((sum, g) => sum + g.tasks.length, 0);
  return el('div', { class: 'tsp-bound', 'data-sec': 'bound-tasks' },
    el('h4', {}, 'Tasks bound to this stage', el('span', { class: 'n' }, `${n} task${n === 1 ? '' : 's'} · each moved here from its plan's own stage`)),
    groups.map((g) => el('div', { class: 'tsp-bgroup', 'data-plan': g.planId ?? '' },
      g.planId
        ? el('a', { class: 'tsp-bplan', href: `#/work/plans/${encodeURIComponent(g.planId)}`, title: `Open ${g.planTitle}` }, g.planTitle)
        : el('span', { class: 'tsp-bplan' }, g.planTitle),
      el('ul', { class: 'tsp-blist' }, g.tasks.map((t) => el('li', { class: 'tsp-brow', 'data-task-id': t.task_id },
        el('span', { class: 'tsp-btitle', title: str(t.title) }, str(t.title)),
        badge(TASK_TONE[t.status] ?? 'neutral', str(t.status).replace('_', ' ')),
        el('span', { class: 'chip chip-stage tsp-chip', 'data-override': '', title: "This task's own stage: it overrides its plan's" }, el('span', { class: 'tsp-ovr' }, OVERRIDE_WORD))))))));
}
